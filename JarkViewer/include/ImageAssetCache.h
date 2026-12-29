#pragma once

// 图像缓存：wstring（文件路径）→ ImageAsset 的 LRU，带后台预读。
//
// 原先是通用模板 `LRU<keyType, valueType>`，但全项目只有看图这一处用它
// （ImageDatabase 的 imgDB），于是按本项目特化：键固定 wstring、值固定 ImageAsset，
// "这条数据占多少字节"直接问 ImageAsset::memoryBytes()——不必再留一层虚函数给测试造假数据，
// 自检直接造小尺寸的真 ImageAsset，量的就是同一套真实计量。
//
// 容量是**条数 + 总字节**双重约束（先到先算）：
//   * 条数最多 CAPACITY(10) 张——管住"几万张小图把索引撑爆"，也贴合"缓存几张"的直觉；
//   * 字节最多 byteBudget——一张 43890x38875 的 8 位图原始 BGR 像素约 4.77 GiB，
//     带 alpha 时约 6.36 GiB；不适合无损压缩的图像只按条数留 4 张仍可超过 20 GiB。
//     巨幅不透明图如能有效压缩，会在发布缓存前保留压缩瓦片和显示层级；预算仍按实际缓存内容计算；
//   * 至少留住 minEntries(2) 张——翻页时"当前图 + 上一张"是最常见的一组，少到 1 张就退化成
//     "每翻一张都重解码"；这是**硬下限**：预算连两张都装不下时也照样留两条（宁可短暂超预算），
//     别再把它"修"成"严格不超预算就只剩一张"。
// 淘汰从最久未用的那头开始，但**跳过外部还持有引用的条目**：踢出去也不释放内存
// （shared_ptr 还在别处），只是白丢一次命中；当前正在显示的那张图被主窗口持有，天然轮不到它。

#include "jarkUtils.h"

#include <unordered_map>
#include <list>
#include <thread>
#include <chrono>
#include <mutex>
#include <condition_variable>
#include <queue>
#include <atomic>
#include <memory>
#include <cstdint>
#include <shared_mutex>
#include <vector>

class ImageAssetCache {
private:
    using Key = std::wstring;
    // 使用shared_ptr包装数据，确保数据不会被意外释放
    using ValuePtr = std::shared_ptr<ImageAsset>;

    // 缓存节点带上"这条数据占多少字节"，供预算淘汰用
    struct Node {
        Key key;
        ValuePtr value;
        size_t bytes = 0;
    };
    using ListIterator = typename std::list<Node>::iterator;

    std::unordered_map<Key, ListIterator> cache_map;
    std::list<Node> cache_list;
    size_t CAPACITY = 10;         // 条数上限
    size_t byteBudget = SIZE_MAX; // 总字节上限（SIZE_MAX = 不限）
    size_t bytesTotal = 0;
    size_t minEntries = 2;        // 条数下限

    // 运行计数：EXIF 面板上那一行与日志都读它（排查"翻页为什么慢"。原子类型，
    // 读的时候不必再抢 cache_mutex）
    std::atomic<uint64_t> decodes_{ 0 };    // 真正跑过几次解码（花掉实打实时间的那次未命中）
    std::atomic<uint64_t> hits_{ 0 };       // 查缓存命中次数
    std::atomic<uint64_t> evictions_{ 0 };  // 被预算/条数上限踢掉的条目数
    std::atomic<uint64_t> gaveUp_{ 0 };     // "剩下的都被外部持有"而放弃回收的次数

    // 预读取相关的成员
    struct PreloadTask {
        Key key;
        std::uint64_t generation;
    };

    std::thread preload_thread;
    std::queue<PreloadTask> preload_queue;
    std::unordered_map<Key, std::uint64_t> preload_pending;
    mutable std::shared_mutex cache_mutex;  // 使用读写锁提高性能（锁顺序：始终先 preload_mutex 再 cache_mutex）
    std::mutex preload_mutex;
    std::condition_variable preload_cv;
    std::condition_variable ready_cv;       // 唤醒等待 getDataPtr 的线程（入库/clear/rename/stop）
    std::atomic<bool> stop_preload{ false };
    bool worker_started = false;
    std::uint64_t preload_generation = 0; // 每次请求独立编号，取消后同路径重请求不会接收旧结果。
    std::uint64_t ready_epoch = 0;

    ValuePtr safeLoad(const Key& key) {
        try {
            return std::make_shared<ImageAsset>(loader(key));
        }
        catch (const std::exception& error) {
            JARK_LOG("ImageAssetCache loader exception: {}", error.what());
        }
        catch (...) {
            JARK_LOG("ImageAssetCache loader unknown exception");
        }
        ImageAsset fallback;
        fallback.format = ImageFormat::Still;
        fallback.placeholder = PlaceholderKind::DecodeFailed;
        fallback.placeholderDetail = key;
        return std::make_shared<ImageAsset>(std::move(fallback));
    }

    bool isPendingLocked(const PreloadTask& task) const {
        const auto it = preload_pending.find(task.key);
        return it != preload_pending.end() && it->second == task.generation;
    }

    void erasePendingLocked(const PreloadTask& task) {
        if (isPendingLocked(task))
            preload_pending.erase(task.key);
    }

    // 预读取工作线程函数
    void preloadWorker() {
        while (true) {
            std::vector<ValuePtr> retired; // 图像析构在两把锁释放后执行
            std::unique_lock<std::mutex> lock(preload_mutex);
            preload_cv.wait(lock, [this] { return !preload_queue.empty() || stop_preload.load(); });

            if (stop_preload) break;

            PreloadTask task = std::move(preload_queue.front());
            preload_queue.pop();
            if (!isPendingLocked(task))
                continue;

            {
                std::shared_lock<std::shared_mutex> cache_lock(cache_mutex);
                if (cache_map.contains(task.key)) {
                    erasePendingLocked(task);
                    ++ready_epoch;
                    lock.unlock();
                    ready_cv.notify_all();
                    continue;
                }
            }
            lock.unlock();

            auto value_ptr = safeLoad(task.key);
            ++decodes_;

            lock.lock();
            if (!stop_preload && isPendingLocked(task)) {
                std::unique_lock<std::shared_mutex> cache_lock(cache_mutex);
                putInternal(task.key, value_ptr, retired);
            }
            erasePendingLocked(task);
            ++ready_epoch;
            lock.unlock();
            ready_cv.notify_all();
        }
    }

    static double mb(size_t bytes) {
        return static_cast<double>(bytes) / (1024.0 * 1024.0);
    }

    // 踢掉一条（条数上限与字节预算两条路径共用），计数记在 evictions_ 上
    void eraseLocked(ListIterator it, std::vector<ValuePtr>& retired) {
        retired.push_back(std::move(it->value));
        bytesTotal -= it->bytes;
        cache_map.erase(it->key);
        cache_list.erase(it);
        ++evictions_;
    }

    // 查找最久未用且未被外部持有的可淘汰节点；全部被外部持有时返回 cache_list.end()。
    ListIterator findUnheldVictimLocked() {
        for (auto it = cache_list.end(); it != cache_list.begin();) {
            --it;
            if (it->value.use_count() == 1)
                return it;
        }
        return cache_list.end();
    }

    // 按预算回收：从最久未用的那头开始踢，但跳过外部还持有引用的条目（踢了也不省内存），
    // 且不把缓存踢到 minEntries 之下。一圈都有人持有时直接放弃，不空转。
    void trimLocked(std::vector<ValuePtr>& retired) {
        size_t evicted = 0;
        const size_t before = bytesTotal;
        while (bytesTotal > byteBudget && cache_map.size() > minEntries) {
            auto victim = findUnheldVictimLocked();
            if (victim == cache_list.end()) {
                ++gaveUp_;
                JARK_LOG("图像缓存回收放弃：剩下的 {} 条都被外部持有（{:.1f} MB > 上限 {:.1f} MB）",
                    cache_map.size(), mb(before), mb(byteBudget));
                break; // 剩下的都被外面持有：没得回收
            }
            eraseLocked(victim, retired);
            ++evicted;
        }
        if (evicted > 0)
            JARK_LOG("图像缓存按字节预算淘汰 {} 条：{:.1f} MB → {:.1f} MB（上限 {:.1f} MB，剩 {} 条）",
                evicted, mb(before), mb(bytesTotal), mb(byteBudget), cache_map.size());
    }

    // 内部put函数，不加锁版本
    void putInternal(const Key& key, ValuePtr value_ptr, std::vector<ValuePtr>& retired) {
        const size_t bytes = value_ptr->memoryBytes();
        auto it = cache_map.find(key);
        if (it != cache_map.end()) {
            bytesTotal += bytes - it->second->bytes;
            it->second->bytes = bytes;
            retired.push_back(std::move(it->second->value));
            it->second->value = value_ptr;
            cache_list.splice(cache_list.begin(), cache_list, it->second);
        }
        else {
            while (cache_map.size() >= CAPACITY) {
                auto victim = findUnheldVictimLocked();
                if (victim == cache_list.end()) {
                    ++gaveUp_;
                    break;
                }
                JARK_LOG("图像缓存按条数上限淘汰 1 条（上限 {} 条，这条 {:.1f} MB）",
                    CAPACITY, mb(victim->bytes));
                eraseLocked(victim, retired);
            }
            cache_list.push_front(Node{ key, value_ptr, bytes });
            cache_map[key] = cache_list.begin();
            bytesTotal += bytes;
        }
        trimLocked(retired);
    }

public:
    explicit ImageAssetCache(bool startPreloadWorker = true) {
        if (startPreloadWorker) {
            worker_started = true;
            preload_thread = std::thread(&ImageAssetCache::preloadWorker, this);
        }
    }

    virtual ~ImageAssetCache() {
        stopPreloadWorker();
    }

    // 停止预读线程（幂等）。派生类必须在自己的析构函数里先调用一次：
    // 预读线程跑的是派生类的 loader()、用的是派生类成员，等 ~ImageAssetCache() 才停线程时
    // 派生部分（含其成员）已经销毁，在途的那次解码会访问已释放的内存。
    void stopPreloadWorker() {
        {
            // 与 wait 共用互斥锁：否则 notify 可能落在 predicate 检查与真正入睡之间，join 永久等不到。
            std::lock_guard lock(preload_mutex);
            stop_preload = true;
            ++ready_epoch;
        }
        preload_cv.notify_all();
        ready_cv.notify_all();
        if (preload_thread.joinable()) {
            preload_thread.join();
        }
    }

    // 禁用拷贝构造和赋值
    ImageAssetCache(const ImageAssetCache&) = delete;
    ImageAssetCache& operator=(const ImageAssetCache&) = delete;

    // 解码一条数据（在预读线程里跑，实现必须线程安全）
    virtual ImageAsset loader(const Key&) = 0;

    std::shared_ptr<ImageAsset> getDataPtr(const Key& key) {
        {
            std::unique_lock<std::shared_mutex> lock(cache_mutex);
            auto it = cache_map.find(key);
            if (it != cache_map.end()) {
                cache_list.splice(cache_list.begin(), cache_list, it->second);
                ++hits_;
                return it->second->value;
            }
        }

        std::unique_lock<std::mutex> preload_lock(preload_mutex);
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
        while (true) {
            {
                std::unique_lock<std::shared_mutex> cache_lock(cache_mutex);
                auto it = cache_map.find(key);
                if (it != cache_map.end()) {
                    cache_list.splice(cache_list.begin(), cache_list, it->second);
                    ++hits_;
                    return it->second->value;
                }
            }

            // 未启动预读线程时直接同步解码，避免无后台线程可唤醒导致 60 秒假死。
            if (!worker_started) {
                preload_pending.erase(key);
                preload_lock.unlock();
                auto value_ptr = safeLoad(key);
                std::vector<ValuePtr> retired;
                ++decodes_;
                {
                    std::lock_guard lock(preload_mutex);
                    std::unique_lock<std::shared_mutex> cache_lock(cache_mutex);
                    putInternal(key, value_ptr, retired);
                    ++ready_epoch;
                }
                ready_cv.notify_all();
                return value_ptr;
            }

            if (stop_preload.load() || !preload_pending.contains(key))
                return nullptr;

            const std::uint64_t observedEpoch = ready_epoch;
            if (!ready_cv.wait_until(preload_lock, deadline, [&] {
                return stop_preload.load() || ready_epoch != observedEpoch || !preload_pending.contains(key);
            })) {
                return nullptr;
            }
        }
    }

    std::shared_ptr<ImageAsset> getSafePtr(const Key& key) {
        requestPreload(key);
        return getDataPtr(key);
    }

    // 非阻塞查缓存：未命中立即返回空（不等待在途预读），供渐进加载每帧轮询
    std::shared_ptr<ImageAsset> tryGetPtr(const Key& key) {
        std::unique_lock<std::shared_mutex> lock(cache_mutex);
        auto it = cache_map.find(key);
        if (it == cache_map.end())
            return nullptr;
        cache_list.splice(cache_list.begin(), cache_list, it->second);
        ++hits_;
        return it->second->value;
    }

    std::shared_ptr<ImageAsset> getSafePtr(const Key& key, const Key& nextKey) {
        if (key == nextKey)
            requestPreload(key);
        else
            requestPreloadBatch({ key, nextKey });

        return getDataPtr(key);
    }

    // 请求预读取指定的key
    void requestPreload(const Key& key) {
        std::lock_guard<std::mutex> lock(preload_mutex);

        if (preload_pending.contains(key))
            return;

        // 使用读锁检查缓存
        {
            std::shared_lock<std::shared_mutex> cache_lock(cache_mutex);
            if (cache_map.contains(key)) {
                return;
            }
        }

        const auto generation = ++preload_generation;
        preload_queue.push(PreloadTask{ key, generation });
        preload_pending[key] = generation;
        preload_cv.notify_one();
    }

    // 批量预读取
    void requestPreloadBatch(const std::vector<Key>& keys) {
        std::lock_guard<std::mutex> lock(preload_mutex);
        bool hasNewTask = false;

        for (const auto& key : keys) {
            if (preload_pending.contains(key)) {
                continue;
            }

            {
                std::shared_lock<std::shared_mutex> cache_lock(cache_mutex);
                if (cache_map.contains(key)) {
                    continue;
                }
            }

            const auto generation = ++preload_generation;
            preload_queue.push(PreloadTask{ key, generation });
            preload_pending[key] = generation;
            hasNewTask = true;
        }

        if (hasNewTask) {
            preload_cv.notify_all();
        }
    }

    void put(const Key& key, ImageAsset&& value) {
        std::vector<ValuePtr> retired;
        auto value_ptr = std::make_shared<ImageAsset>(std::move(value));
        {
            std::lock_guard<std::mutex> preload_lock(preload_mutex);
            std::unique_lock<std::shared_mutex> lock(cache_mutex);
            putInternal(key, value_ptr, retired);
            ++ready_epoch;
        }
        ready_cv.notify_all();
    }

    // 磁盘改名成功后只迁移索引，保留像素、LRU 位置与邻图任务。源条目若已淘汰，
    // 可用界面仍持有的真图补入；加载中不能传上一张图或渐进预览作替代。
    bool renameKey(const Key& oldKey, const Key& newKey, ValuePtr loaded = {}) {
        std::vector<ValuePtr> retired;
        bool result = false;
        {
            std::lock_guard preload_lock(preload_mutex);
            std::unique_lock cache_lock(cache_mutex);
            if (oldKey == newKey)
                return cache_map.contains(oldKey);

            // 同时撤销两条路径的排队/在途结果，防止旧文件或旧目标的迟到解码覆盖新索引。
            preload_pending.erase(oldKey);
            preload_pending.erase(newKey);
            ++ready_epoch;
            if (const auto target = cache_map.find(newKey); target != cache_map.end())
                eraseLocked(target->second, retired);

            auto node = cache_map.extract(oldKey);
            const auto& asset = node.empty() ? loaded : node.mapped()->value;
            if (asset && asset->placeholder != PlaceholderKind::None && asset->placeholderDetail == oldKey) {
                asset->placeholderDetail = newKey;
                asset->placeholderStamp = 0; // 失败占位仍复用资源，但下一帧需显示新路径。
            }
            if (node.empty()) {
                if (!loaded) {
                    result = false;
                }
                else {
                    putInternal(newKey, std::move(loaded), retired);
                    result = true;
                }
            }
            else {
                node.key() = newKey;
                node.mapped()->key = newKey;
                bytesTotal -= node.mapped()->bytes;
                node.mapped()->bytes = asset->memoryBytes();
                bytesTotal += node.mapped()->bytes;
                cache_map.insert(std::move(node));
                result = true;
            }
        }
        ready_cv.notify_all();
        return result;
    }

    void clear() {
        decltype(cache_list) retired;
        {
            std::lock_guard<std::mutex> preload_lock(preload_mutex);
            std::unique_lock<std::shared_mutex> cache_lock(cache_mutex);

            ++preload_generation;
            ++ready_epoch;

            cache_map.clear();
            cache_list.swap(retired);
            bytesTotal = 0;

            std::queue<PreloadTask> empty_queue;
            preload_queue.swap(empty_queue);
            preload_pending.clear();
        }
        ready_cv.notify_all();
    }

    size_t size() const {
        std::shared_lock<std::shared_mutex> lock(cache_mutex);
        return cache_map.size();
    }

    // 缓存里所有条目合计占用的字节（估算值，见 ImageAsset::memoryBytes）
    size_t bytes() const {
        std::shared_lock<std::shared_mutex> lock(cache_mutex);
        return bytesTotal;
    }

    size_t byteBudgetBytes() const {
        std::shared_lock<std::shared_mutex> lock(cache_mutex);
        return byteBudget;
    }

    // 总字节上限（0 视为不限）。调小会立刻回收一次；已经超预算但"没得回收"时保持超着
    // （剩下的都被外面持有，或者已经只剩 minEntries 条）。
    void setByteBudget(size_t budget) {
        std::vector<ValuePtr> retired;
        std::unique_lock<std::shared_mutex> lock(cache_mutex);
        byteBudget = budget == 0 ? SIZE_MAX : budget;
        trimLocked(retired);
    }

    // 外部原地升级位图（如矢量光栅升级/高清块分配与释放）后同步刷新该条目字节计数并按预算回收。
    void refreshBytes(const Key& key) {
        std::vector<ValuePtr> retired;
        std::unique_lock<std::shared_mutex> lock(cache_mutex);
        auto it = cache_map.find(key);
        if (it == cache_map.end() || !it->second->value)
            return;
        const size_t nextBytes = it->second->value->memoryBytes();
        bytesTotal += nextBytes - it->second->bytes;
        it->second->bytes = nextBytes;
        trimLocked(retired);
    }

    void setCapacity(size_t capacity) {
        std::vector<ValuePtr> retired;
        capacity = std::clamp<size_t>(capacity, 3, 4096);

        std::unique_lock<std::shared_mutex> lock(cache_mutex);
        CAPACITY = capacity;

        while (cache_map.size() > CAPACITY) {
            auto victim = findUnheldVictimLocked();
            if (victim == cache_list.end()) {
                ++gaveUp_;
                break;
            }
            eraseLocked(victim, retired);
        }
    }

    // 条数下限（默认 2）：预算再紧也要留下的条目数
    void setMinEntries(size_t entries) {
        std::unique_lock<std::shared_mutex> lock(cache_mutex);
        minEntries = entries < 1 ? 1 : entries;
    }

    // 运行状态快照：EXIF 面板上那两行、以及排查"翻页为什么慢"时看的都是它。
    //   decodes / hits       —— 真解码了几次（＝花钱的那次未命中）/ 查中了几次
    //   evictions / gaveUp   —— 被预算或条数上限踢掉几条 / 因"剩下的都被外部持有"放弃回收几次
    struct Stats {
        size_t entries = 0;
        size_t bytes = 0;
        size_t budget = 0;
        size_t capacity = 0;
        uint64_t decodes = 0;
        uint64_t hits = 0;
        uint64_t evictions = 0;
        uint64_t gaveUp = 0;
    };

    Stats stats() const {
        std::shared_lock<std::shared_mutex> lock(cache_mutex);
        Stats snapshot;
        snapshot.entries = cache_map.size();
        snapshot.bytes = bytesTotal;
        snapshot.budget = byteBudget;
        snapshot.capacity = CAPACITY;
        snapshot.decodes = decodes_.load(std::memory_order_relaxed);
        snapshot.hits = hits_.load(std::memory_order_relaxed);
        snapshot.evictions = evictions_.load(std::memory_order_relaxed);
        snapshot.gaveUp = gaveUp_.load(std::memory_order_relaxed);
        return snapshot;
    }

    // 该不该预取邻图：当前图大到"两张装不进预算"就不该了。预取的价值是翻页零等待，
    // 而预算只约束得住"可以不持有的"——当前图必须留着，硬解下一张就是把内存翻倍，
    // 而那种图的翻页本来就要重解码一两分钟，省下的那点时间远不值。
    // 看图窗口的 shouldPrefetchNeighbor() 调它；本函数是纯判定，--probe --cache-test 钉边界。
    static bool shouldPrefetchNeighbor(size_t currentBytes, size_t budgetBytes) {
        if (budgetBytes == 0 || budgetBytes == SIZE_MAX)
            return true; // 不限字节就随便预取
        return currentBytes <= budgetBytes / 2;
    }
};
