#pragma once

#include <algorithm>
#include <cctype>
#include <cstring>
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include <tinyxml2.h>

// 因lunaSVG不支持<switch>标签，需预处理SVG；
// 另外 lunaSVG 也不认识 CSS Color 5 的 light-dark() 与自定义属性 var()，
// 颜色值被判为无效时它会把**整个图元丢掉不画**（draw.io / 现代设计工具导出的 SVG 常见），
// 所以在解码前把这两类函数折叠成字面量。
class SVGPreprocessor {
public:
    std::string preprocessSVG(const char* svgContentPtr, size_t nBytes, const std::string& language = "en") {
        if (!svgContentPtr || nBytes == 0) {
            return {};
        }

        cv::tinyxml2::XMLDocument doc;
        if (doc.Parse(svgContentPtr, nBytes) != cv::tinyxml2::XML_SUCCESS) {
            return {};
        }

        size_t remainingCloneNodes = kMaxClonedNodes;
        processSwitchElements(doc.RootElement(), language, 0, remainingCloneNodes);

        std::map<std::string, std::string> customProperties;
        collectCustomProperties(doc.RootElement(), customProperties, 0);

        CssResolutionBudget budget;
        resolveCssValues(doc.RootElement(), customProperties, budget, 0);

        cv::tinyxml2::XMLPrinter printer;
        doc.Print(&printer);
        return printer.CStr();
    }

private:
    static constexpr int kMaxDomDepth = 128;
    static constexpr size_t kMaxClonedNodes = 16384;
    static constexpr int kMaxCssResolveDepth = 8;
    static constexpr int kMaxCssStepsPerValue = 64;
    static constexpr size_t kMaxDocumentCssSubstitutions = 4096;
    static constexpr size_t kMaxCssValueBytes = 64 * 1024;
    static constexpr size_t kMaxStyleTextBytes = 1024 * 1024;
    static constexpr size_t kMaxCustomProperties = 4096;
    static constexpr size_t kMaxCustomPropertyNameBytes = 256;

    struct CssResolutionBudget {
        size_t remainingSubstitutions = kMaxDocumentCssSubstitutions;
    };

    // ---------------- <switch> / systemLanguage ----------------

    void processSwitchElements(cv::tinyxml2::XMLElement* element, const std::string& language,
        int depth, size_t& remainingCloneNodes) {
        if (!element || depth > kMaxDomDepth) return;

        // 先处理所有子元素中的switch（深度优先）
        std::vector<cv::tinyxml2::XMLElement*> children;
        for (auto child = element->FirstChildElement(); child; child = child->NextSiblingElement()) {
            children.push_back(child);
        }

        for (auto child : children) {
            processSwitchElements(child, language, depth + 1, remainingCloneNodes);
        }

        // 处理当前元素如果是 switch
        if (element->Name() && std::strcmp(element->Name(), "switch") == 0) {
            processSwitchElement(element, language, depth, remainingCloneNodes);
        }
    }

    void processSwitchElement(cv::tinyxml2::XMLElement* switchElement, const std::string& language,
        int depth, size_t& remainingCloneNodes) {
        cv::tinyxml2::XMLElement* selectedChild = nullptr;

        // 按顺序检查子元素
        for (auto child = switchElement->FirstChildElement(); child; child = child->NextSiblingElement()) {
            if (shouldSelectElement(child, language)) {
                selectedChild = child;
                break;
            }
        }

        auto parent = switchElement->Parent();
        if (!parent) {
            return;
        }

        if (selectedChild) {
            auto doc = switchElement->GetDocument();
            if (!doc) {
                return;
            }

            // 手动克隆选中的元素（受 DOM 深度与节点总数上限约束）
            auto clonedElement = cloneElement(selectedChild, doc, depth, remainingCloneNodes);
            if (!clonedElement) {
                return;
            }

            // 替换 switch 元素
            parent->InsertAfterChild(switchElement, clonedElement);
            parent->DeleteChild(switchElement);
        }
        else {
            // 如果没有匹配的元素，删除整个switch
            parent->DeleteChild(switchElement);
        }
    }

    // 手动实现元素克隆
    cv::tinyxml2::XMLElement* cloneElement(cv::tinyxml2::XMLElement* source, cv::tinyxml2::XMLDocument* doc,
        int depth, size_t& remainingCloneNodes) {
        if (!source || !doc || depth > kMaxDomDepth || remainingCloneNodes == 0) {
            return nullptr;
        }
        --remainingCloneNodes;

        auto cloned = doc->NewElement(source->Name());

        // 复制属性
        for (auto attr = source->FirstAttribute(); attr; attr = attr->Next()) {
            cloned->SetAttribute(attr->Name(), attr->Value());
        }

        // 复制文本内容
        if (source->GetText()) {
            cloned->SetText(source->GetText());
        }

        // 递归复制子元素
        if (depth < kMaxDomDepth && remainingCloneNodes > 0) {
            for (auto child = source->FirstChildElement(); child && remainingCloneNodes > 0; child = child->NextSiblingElement()) {
                auto clonedChild = cloneElement(child, doc, depth + 1, remainingCloneNodes);
                if (clonedChild) {
                    cloned->InsertEndChild(clonedChild);
                }
            }
        }

        return cloned;
    }

    bool shouldSelectElement(cv::tinyxml2::XMLElement* element, const std::string& language) {
        // 检查 systemLanguage 属性
        const char* systemLang = element->Attribute("systemLanguage");
        if (systemLang) {
            std::string lang(systemLang);
            // 支持语言列表（空格分隔）
            return lang.find(language) != std::string::npos ||
                lang.find(language.substr(0, 2)) != std::string::npos;
        }

        // foreignObject 及其依赖的 SVG 1.1 Extensibility 特性 lunaSVG 都不支持。
        // draw.io 等导出的画布是 <switch><foreignObject …/><text …/></switch>：
        // 前者放 XHTML 文本，后者是等价的 <text> 兜底。必须在这里把前者判为不可用，
        // 否则会选中画不出来的 foreignObject、同时把兜底 <text> 删掉——整张图的文字全丢。
        if (std::strcmp(element->Name(), "foreignObject") == 0)
            return false;

        // 检查 requiredFeatures 属性
        const char* requiredFeatures = element->Attribute("requiredFeatures");
        if (requiredFeatures) {
            // 认得的只有 Extensibility（不支持）；其余特性暂时按支持处理
            return std::string(requiredFeatures).find("Extensibility") == std::string::npos;
        }

        // 检查 requiredExtensions 属性
        const char* requiredExtensions = element->Attribute("requiredExtensions");
        if (requiredExtensions) {
            // lunaSVG通常不支持扩展，返回false
            return false;
        }

        // 没有条件属性的元素总是被选中
        return true;
    }

    // ---------------- CSS 函数折叠（light-dark / var） ----------------

    static std::string trimCopy(const std::string& text) {
        size_t begin = 0;
        size_t end = text.size();
        while (begin < end && std::isspace(static_cast<unsigned char>(text[begin]))) ++begin;
        while (end > begin && std::isspace(static_cast<unsigned char>(text[end - 1]))) --end;
        return text.substr(begin, end - begin);
    }

    // 不区分大小写地在 value 中查找函数名（含左括号）第一次出现的位置
    static size_t findFunction(const std::string& value, const char* name, size_t from) {
        const size_t nameLength = std::strlen(name);
        if (value.size() < nameLength) return std::string::npos;
        for (size_t pos = from; pos + nameLength <= value.size(); ++pos) {
            size_t i = 0;
            for (; i < nameLength; ++i) {
                if (std::tolower(static_cast<unsigned char>(value[pos + i])) !=
                    std::tolower(static_cast<unsigned char>(name[i]))) {
                    break;
                }
            }
            if (i == nameLength) return pos;
        }
        return std::string::npos;
    }

    static bool needsCssResolution(const std::string& value) {
        return findFunction(value, "var(", 0) != std::string::npos ||
            findFunction(value, "light-dark(", 0) != std::string::npos;
    }

    // 从 '(' 开始匹配到同层的 ')'，按顶层逗号切分实参；
    // 返回结束括号之后的位置（括号不配对时返回 npos）
    static size_t splitArguments(const std::string& text, size_t openParen,
        std::vector<std::string>& args, size_t& closeParen) {
        int depth = 0;
        size_t argStart = openParen + 1;
        for (size_t i = openParen; i < text.size(); ++i) {
            const char c = text[i];
            if (c == '(') {
                ++depth;
            }
            else if (c == ')') {
                if (--depth == 0) {
                    args.push_back(trimCopy(text.substr(argStart, i - argStart)));
                    closeParen = i;
                    return i + 1;
                }
            }
            else if (c == ',' && depth == 1) {
                args.push_back(trimCopy(text.substr(argStart, i - argStart)));
                argStart = i + 1;
            }
        }
        return std::string::npos;
    }

    // 把 var(--x[, fallback]) / light-dark(a, b) 折叠成 lunaSVG 认得的字面量。
    // light-dark 取**亮色分支**：查看器画布深浅主题下都保持可读，且结果不随主题变化
    // （位图光栅化结果会进 LRU 缓存，随主题变化的颜色没有意义）。
    // 通过活跃变量集合阻断环引用、单值字节上限和整文档总替换预算防止指数展开（Billion Laughs）。
    static std::string resolveCssValue(const std::string& input,
        const std::map<std::string, std::string>& properties, int depth,
        CssResolutionBudget& budget, std::vector<std::string_view>& activeVars,
        size_t maxOutputBytes) {
        if (depth > kMaxCssResolveDepth || budget.remainingSubstitutions == 0 || input.size() > maxOutputBytes)
            return input;

        std::string value = input;
        for (int guard = 0; guard < kMaxCssStepsPerValue && budget.remainingSubstitutions > 0; ++guard) {
            const size_t varPos = findFunction(value, "var(", 0);
            const size_t lightDarkPos = findFunction(value, "light-dark(", 0);
            if (varPos == std::string::npos && lightDarkPos == std::string::npos)
                break;

            const bool isVar = lightDarkPos == std::string::npos ||
                (varPos != std::string::npos && varPos <= lightDarkPos);
            const size_t pos = isVar ? varPos : lightDarkPos;
            const size_t openParen = pos + (isVar ? 3 : 10); // "var" / "light-dark" 的长度

            std::vector<std::string> args;
            size_t closeParen = 0;
            if (splitArguments(value, openParen, args, closeParen) == std::string::npos)
                break; // 括号不配对，放弃

            --budget.remainingSubstitutions;

            std::string replacement;
            bool resolved = true;
            if (isVar) {
                if (args.empty() || args[0].rfind("--", 0) != 0) {
                    resolved = false;
                }
                else {
                    const std::string_view varName(args[0]);
                    if (std::find(activeVars.begin(), activeVars.end(), varName) != activeVars.end()) {
                        // 检测到环引用（如 --a: var(--b); --b: var(--a)），停止展开
                        resolved = false;
                    }
                    else {
                        const auto found = properties.find(args[0]);
                        if (found != properties.end()) {
                            activeVars.push_back(found->first);
                            replacement = resolveCssValue(found->second, properties, depth + 1,
                                budget, activeVars, kMaxCssValueBytes);
                            activeVars.pop_back();
                        }
                        else if (args.size() >= 2) {
                            replacement = resolveCssValue(args[1], properties, depth + 1,
                                budget, activeVars, kMaxCssValueBytes);
                        }
                        else {
                            resolved = false; // 未定义且没有回退值：保持原样
                        }
                    }
                }
            }
            else {
                if (args.empty()) {
                    resolved = false;
                }
                else {
                    replacement = resolveCssValue(args[0], properties, depth + 1,
                        budget, activeVars, kMaxCssValueBytes);
                }
            }

            if (!resolved)
                break; // 不认识或存在循环依赖的写法，避免原地打转

            const size_t replaceLen = closeParen - pos + 1;
            if (replacement.size() > maxOutputBytes ||
                value.size() - replaceLen > maxOutputBytes - replacement.size()) {
                break; // 超出输出字节预算，停止继续展开
            }

            value.replace(pos, replaceLen, replacement);
        }
        return value;
    }

    // 抓取 `--name: value`：既覆盖 <style> 规则表里的 :root{...}，也覆盖内联 style 属性
    static void extractCustomProperties(std::string_view css,
        std::map<std::string, std::string>& properties, size_t maxCssBytes) {
        if (css.size() > maxCssBytes)
            return;
        size_t pos = 0;
        while ((pos = css.find("--", pos)) != std::string_view::npos) {
            const size_t nameStart = pos;
            size_t nameEnd = nameStart + 2;
            while (nameEnd < css.size()) {
                const char c = css[nameEnd];
                if (std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_') ++nameEnd;
                else break;
            }
            if (nameEnd == nameStart + 2 || nameEnd - nameStart > kMaxCustomPropertyNameBytes) {
                pos = nameEnd;
                continue;
            }

            size_t colon = nameEnd;
            while (colon < css.size() && std::isspace(static_cast<unsigned char>(css[colon]))) ++colon;
            if (colon >= css.size() || css[colon] != ':') {
                pos = nameEnd;
                continue;
            }
            ++colon;

            size_t valueEnd = colon;
            while (valueEnd < css.size() && css[valueEnd] != ';' && css[valueEnd] != '}') ++valueEnd;

            if (valueEnd - colon <= kMaxCssValueBytes) {
                const std::string name(css.substr(nameStart, nameEnd - nameStart));
                const std::string propValue = trimCopy(std::string(css.substr(colon, valueEnd - colon)));
                if (!propValue.empty() && propValue.size() <= kMaxCssValueBytes) {
                    if (properties.size() < kMaxCustomProperties || properties.find(name) != properties.end())
                        properties[name] = propValue;
                }
            }
            pos = valueEnd;
        }
    }

    void collectCustomProperties(cv::tinyxml2::XMLElement* element,
        std::map<std::string, std::string>& properties, int depth) {
        if (!element || depth > kMaxDomDepth) return;

        if (element->Name() && std::strcmp(element->Name(), "style") == 0) {
            if (const char* text = element->GetText())
                extractCustomProperties(text, properties, kMaxStyleTextBytes);
        }
        if (const char* style = element->Attribute("style"))
            extractCustomProperties(style, properties, kMaxCssValueBytes);

        for (auto child = element->FirstChildElement(); child; child = child->NextSiblingElement())
            collectCustomProperties(child, properties, depth + 1);
    }

    void resolveCssValues(cv::tinyxml2::XMLElement* element,
        const std::map<std::string, std::string>& properties,
        CssResolutionBudget& budget, int depth) {
        if (!element || depth > kMaxDomDepth || budget.remainingSubstitutions == 0) return;

        std::vector<std::string_view> activeVars;
        activeVars.reserve(kMaxCssResolveDepth + 1);

        // XMLAttribute 只读，改动要经回 XMLElement::SetAttribute（按名字匹配已有属性）；
        // 先把结果收集起来，避免遍历过程中创建属性导致迭代器失效
        std::vector<std::pair<std::string, std::string>> updates;
        for (auto attr = element->FirstAttribute(); attr && budget.remainingSubstitutions > 0; attr = attr->Next()) {
            const std::string original = attr->Value() ? attr->Value() : "";
            if (original.size() > kMaxCssValueBytes || !needsCssResolution(original))
                continue;
            activeVars.clear();
            const std::string resolved = resolveCssValue(original, properties, 0,
                budget, activeVars, kMaxCssValueBytes);
            if (resolved != original)
                updates.emplace_back(attr->Name() ? attr->Name() : "", resolved);
        }
        for (const auto& [name, value] : updates)
            element->SetAttribute(name.c_str(), value.c_str());

        if (budget.remainingSubstitutions > 0 && element->Name() && std::strcmp(element->Name(), "style") == 0) {
            if (const char* text = element->GetText()) {
                const std::string original(text);
                if (original.size() <= kMaxStyleTextBytes && needsCssResolution(original)) {
                    activeVars.clear();
                    const std::string resolved = resolveCssValue(original, properties, 0,
                        budget, activeVars, kMaxStyleTextBytes);
                    if (resolved != original)
                        element->SetText(resolved.c_str());
                }
            }
        }

        for (auto child = element->FirstChildElement(); child && budget.remainingSubstitutions > 0; child = child->NextSiblingElement())
            resolveCssValues(child, properties, budget, depth + 1);
    }
};
