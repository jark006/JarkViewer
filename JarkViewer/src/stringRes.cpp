#include "jarkUtils.h"

#include "Localization.h"
#include <array>
#include <string_view>

// 字符串 ID 保持兼容且与条目排列顺序无关；新增文案分配新的尾部 ID。
constexpr size_t STRING_MAX_NUM = 1024;

namespace {

using LocalizedRow = std::array<std::string_view, jark::kLanguageCount>;

template <typename Id>
struct LocalizedEntry {
    Id id;
    LocalizedRow translations;
};

template <typename Id, size_t N>
consteval bool hasEveryIdOnce(const LocalizedEntry<Id> (&entries)[N], size_t expectedCount) {
    if (expectedCount > STRING_MAX_NUM || N != expectedCount)
        return false;
    std::array<bool, STRING_MAX_NUM> seen{};
    for (const auto& entry : entries) {
        const size_t index = static_cast<size_t>(entry.id);
        if (index >= expectedCount || seen[index])
            return false;
        seen[index] = true;
    }
    for (size_t index = 0; index < expectedCount; ++index) {
        if (!seen[index])
            return false;
    }
    return true;
}

template <typename Id, size_t N>
consteval auto makeLookup(const LocalizedEntry<Id> (&entries)[N]) {
    std::array<LocalizedRow, STRING_MAX_NUM> lookup{};
    for (const auto& entry : entries)
        lookup[static_cast<size_t>(entry.id)] = entry.translations;
    return lookup;
}

// 每项由具名 ID 关联六种语言，表内位置不再参与 ID 计算。
constexpr LocalizedEntry<UIStringId> UIStringEntries[] = {
    {UIStringId::Null, {"NULL", "NULL", "NULL", "NULL", "NULL", "NULL"}},
    {UIStringId::Settings, {"设置", "設定", "Settings", "設定", "설정", "Настройки"}},
    {UIStringId::General, {"常规", "一般", "General", "一般", "일반", "Общие"}},
    {UIStringId::Association, {"文件关联", "檔案關聯", "Association", "ファイル関連付け", "파일 연결", "Ассоциации"}},
    {UIStringId::Help, {"帮助", "說明", "Help", "ヘルプ", "도움말", "Справка"}},
    {UIStringId::About, {"关于", "關於", "About", "このアプリについて", "정보", "О программе"}},
    {UIStringId::CommonFormats, {"常见格式", "常見格式", "Common Formats", "よく使う形式", "일반 형식", "Популярные форматы"}},
    {UIStringId::SelectCommon, {"选择常用", "選擇常用", "Select Common", "よく使う形式を選択", "일반 형식 선택", "Выбрать популярные"}},
    {UIStringId::SelectAll, {"全选", "全選", "Select All", "すべて選択", "모두 선택", "Выбрать все"}},
    {UIStringId::ClearAll, {"全不选", "全部取消", "Clear All", "すべて解除", "모두 해제", "Снять все"}},
    {UIStringId::Apply, {"立即关联", "立即關聯", "Apply", "適用", "적용", "Применить"}},
    {UIStringId::PortableAssociationInstructions, {"本软件原生绿色单文件，请把软件放置到合适位置再关联文件格式，若软件位置变化则需重新关联。\n若不再使用本软件，请点击【全不选】再点击【立即关联】即可移除所有关联关系。",
     "本軟體為原生綠色單一檔案，請先把軟體放到合適的位置再關聯檔案格式；若軟體位置有變動，需重新關聯。\n若不再使用本軟體，請點擊【全部取消】再點擊【立即關聯】，即可移除所有關聯。",
     "This software is a portable single file.  Please place the software in an appropriate location before associating file formats.\nIf you no longer to use this software,  please click \"Clear All\" and then click \"Apply\" to remove all associations.",
     "本ソフトは単一ファイルで動作します。先にソフトを適切な場所に置いてから関連付けを行ってください。場所を移動した場合は再関連付けが必要です。\n使用をやめる場合は【すべて解除】→【適用】で関連付けを削除できます。",
     "이 프로그램은 단일 파일로 동작합니다. 먼저 적절한 위치에 둔 뒤 파일 연결을 설정하세요. 위치가 바뀌면 다시 연결해야 합니다.\n더 이상 사용하지 않으면 [모두 해제] 후 [적용]을 눌러 연결을 제거할 수 있습니다.", "Программа является портативной и состоит из одного файла. Разместите её в подходящем месте перед связыванием форматов; при перемещении потребуется связать заново.\nЕсли программа больше не нужна, нажмите «Снять все», затем «Применить», чтобы удалить все ассоциации."}},
    {UIStringId::RotateAnimation, {"旋转动画", "旋轉動畫", "Rotate Animation", "回転アニメーション", "회전 애니메이션", "Анимация поворота"}},
    {UIStringId::ZoomAnimation, {"缩放动画", "縮放動畫", "Zoom Animation", "ズームアニメーション", "확대/축소 애니메이션", "Анимация масштаба"}},
    {UIStringId::ConfirmBeforeDelete, {"删除前提示", "刪除前提示", "Confirm Before Delete", "削除前に確認", "삭제 전 확인", "Подтверждать удаление"}},
    {UIStringId::ICCColorManagement, {"ICC色彩管理", "ICC 色彩管理", "ICC Color Management", "ICC カラーマネジメント", "ICC 색상 관리", "Управление цветом ICC"}},
    {UIStringId::SwitchAnimationMode, {"切换动画模式", "切換動畫模式", "Switch Animation Mode", "切替アニメーション", "전환 애니메이션 모드", "Режим смены изображений"}},
    {UIStringId::SlideshowOrder, {"幻灯片顺序", "幻燈片順序", "Slideshow Order", "スライドショー順序", "슬라이드쇼 순서", "Порядок слайд-шоу"}},
    {UIStringId::SlideshowIntervalSeconds, {"幻灯片间隔(秒)", "幻燈片間隔(秒)", "Slideshow Interval (seconds)", "スライドショー間隔（秒）", "슬라이드쇼 간격(초)", "Интервал слайд-шоу (сек)"}},
    {UIStringId::BuildTime, {"编译时间", "編譯時間", "Build time", "ビルド日時", "빌드 시간", "Время сборки"}}, // （关于页与日期拼成一行："编译时间 2026-… UTC+8"）
    {UIStringId::SwitchAnimationLabel, {"切图动画", "切圖動畫", "SwitchAnim", "切替アニメ", "전환 애니메이션", "Смена изображений"}},
    {UIStringId::Off, {"无动画", "無動畫", "Off", "なし", "없음", "Нет"}},
    {UIStringId::Vertical, {"上下滑动", "上下滑動", "Vertical", "上下スライド", "상하 슬라이드", "Вертикально"}},
    {UIStringId::Horizontal, {"左右滑动", "左右滑動", "Horizontal", "左右スライド", "좌우 슬라이드", "Горизонтально"}},
    {UIStringId::Theme, {"主题", "主題", "Theme", "テーマ", "테마", "Тема"}},
    {UIStringId::System, {"跟随系统", "跟隨系統", "System", "システムに従う", "시스템 설정", "Системная"}},
    {UIStringId::Light, {"浅色", "淺色", "Light", "ライト", "라이트", "Светлая"}},
    {UIStringId::Dark, {"深色", "深色", "Dark", "ダーク", "다크", "Тёмная"}},
    {UIStringId::Language, {"语言", "語言", "Language", "言語", "언어", "Язык"}},
    {UIStringId::Print1, {"打印", "列印", "Print", "印刷", "인쇄", "Печать"}},
    // 语言选项：各语言用自己的写法显示
    {UIStringId::SimplifiedChineseName, {"简体中文", "简体中文", "简体中文", "简体中文", "简体中文", "简体中文"}},
    {UIStringId::English, {"English", "English", "English", "English", "English", "English"}},
    {UIStringId::UseCtrlOOr, {"使用Ctrl+O或拖入图像文件打开", "使用 Ctrl+O 或拖入圖像檔案開啟", "Use Ctrl+O or drag the image file to open.", "Ctrl+O または画像ファイルをドラッグして開く", "Ctrl+O 또는 이미지 파일을 끌어다 놓아 여세요", "Откройте файл через Ctrl+O или перетащите его в окно"}},
    {UIStringId::ImageFormatNotSupported, {"图像格式不支持", "圖像格式不支援", "Image format not supported", "対応していない画像形式です", "지원하지 않는 이미지 형식입니다", "Формат изображения не поддерживается"}},
    {UIStringId::Jarkviewer, {"JarkViewer看图", "JarkViewer 看圖", "JarkViewer", "JarkViewer", "JarkViewer", "JarkViewer"}},
    {UIStringId::Error, {"错误", "錯誤", "Error", "エラー", "오류", "Ошибка"}},
    {UIStringId::Rightclick, {"鼠标右键", "滑鼠右鍵", "RightClick", "右クリック", "마우스 오른쪽", "Правая кнопка"}},
    {UIStringId::Menu, {"菜单", "選單", "Menu", "メニュー", "메뉴", "Меню"}},
    {UIStringId::Exit, {"退出程序", "結束程式", "Exit", "終了", "종료", "Выход"}},
    {UIStringId::Path, {"路径", "路徑", "Path", "パス", "경로", "Путь"}},
    {UIStringId::ImageFileSize, {"大小", "大小", "FileSize", "サイズ", "크기", "Размер"}},
    {UIStringId::Resolution, {"分辨率", "解析度", "Resolution", "解像度", "해상도", "Разрешение"}},
    {UIStringId::PressCToCopy, {"【按 C 键复制图像全部信息】", "【按 C 鍵複製影像全部資訊】", "[Press C to copy all image information]", "【C キーで全情報をコピー】", "[C 키로 모든 정보 복사]", "【Нажмите C, чтобы скопировать всю информацию об изображении】"}},
    {UIStringId::PositivePrompt, {"\n正提示词: ", "\n正提示詞: ", "\nPositive prompt: ", "\nポジティブプロンプト: ", "\n긍정 프롬프트: ", "\nПоложительный промпт: "}},
    {UIStringId::NegativePrompt, {"\n\n反提示词: ", "\n\n負提示詞: ", "\n\nNegative prompt: ", "\n\nネガティブプロンプト: ", "\n\n부정 프롬프트: ", "\n\nОтрицательный промпт: "}},
    {UIStringId::ParameterSteps, {"\n\n参数: Steps:", "\n\n參數: Steps:", "\n\nParameter: Steps:", "\n\nパラメータ: Steps:", "\n\n매개변수: Steps:", "\n\nПараметры: Steps:"}},
    {UIStringId::AIGeneratedImagePrompt, {"\n\nAI生图提示词:\n", "\n\nAI 生圖提示詞:\n", "\n\nAI-generated image prompt:\n", "\n\nAI 生成プロンプト:\n", "\n\nAI 생성 프롬프트:\n", "\n\nПромпт AI-генерации:\n"}},
    {UIStringId::NorthLatitude, {"北纬 N", "北緯 N", "North Latitude", "北緯 N", "북위 N", "Северная широта"}},
    {UIStringId::SouthLatitude, {"南纬 S", "南緯 S", "South Latitude", "南緯 S", "남위 S", "Южная широта"}},
    {UIStringId::EastLongitude, {"东经 E", "東經 E", "East Longitude", "東経 E", "동경 E", "Восточная долгота"}},
    {UIStringId::WestLongitude, {"西经 W", "西經 W", "West Longitude", "西経 W", "서경 W", "Западная долгота"}},
    {UIStringId::NumberOfSubimage, {"子图数量", "子圖數量", "Number of subImage", "サブ画像数", "하위 이미지 수", "Число вложенных изображений"}},
    {UIStringId::ComfyUIWorkflowPrompt, {"\n\nAI生图提示词 ComfyUI工作流.json\n", "\n\nAI 生圖提示詞 ComfyUI 工作流.json\n", "\n\nAI-generated image prompt ComfyUI_workflow.json\n", "\n\nAI 生成プロンプト ComfyUI ワークフロー.json\n", "\n\nAI 생성 프롬프트 ComfyUI 워크플로.json\n", "\n\nПромпт AI-генерации ComfyUI_workflow.json\n"}},
    {UIStringId::EXIFOrientation, {"\n方向: ", "\n方向: ", "\nExif.Image.Orientation: ", "\n方向: ", "\n방향: ", "\nОриентация: "}},
    {UIStringId::PreferOneToOneDisplay, {"优先1:1显示", "優先 1:1 顯示", "Prefer 1:1 Display", "1:1 表示を優先", "1:1 표시 우선", "Предпочитать масштаб 1:1"}},
    // 语言选项的母语写法（与 Language 枚举顺序一致：简中 / 繁中 / English / 日本語 / 한국어）
    {UIStringId::TraditionalChineseName, {"繁體中文", "繁體中文", "繁體中文", "繁體中文", "繁體中文", "繁體中文"}},
    {UIStringId::JapaneseName, {"日本語", "日本語", "日本語", "日本語", "日本語", "日本語"}},
    {UIStringId::KoreanName, {"한국어", "한국어", "한국어", "한국어", "한국어", "한국어"}},
    // —— 批量处理界面（使用具名 ID，可按功能分组）——
    {UIStringId::Batch, {"批量处理", "批次處理", "Batch", "バッチ処理", "일괄 처리", "Пакетная обработка"}},
    {UIStringId::FilesToProcess, {"选择要处理的文件", "選擇要處理的檔案", "Files to process", "処理するファイル", "처리할 파일", "Файлы для обработки"}},
    {UIStringId::Convert, {"转换", "轉換", "Convert", "変換", "변환", "Конвертация"}},
    {UIStringId::Rename1, {"重命名", "重新命名", "Rename", "名前変更", "이름 바꾸기", "Переименование"}},
    {UIStringId::RotateFlip, {"旋转/翻转", "旋轉/翻轉", "Rotate/Flip", "回転/反転", "회전/뒤집기", "Поворот/отражение"}},
    {UIStringId::Delete, {"删除", "刪除", "Delete", "削除", "삭제", "Удаление"}},
    {UIStringId::OutputFormat, {"输出格式", "輸出格式", "Output format", "出力形式", "출력 형식", "Формат вывода"}},
    {UIStringId::Keep, {"不变", "不變", "Keep", "変更なし", "유지", "Без изменений"}},
    {UIStringId::Color1, {"彩色", "彩色", "Color", "カラー", "컬러", "Цветной"}},
    {UIStringId::Grayscale, {"黑白", "黑白", "Grayscale", "グレースケール", "흑백", "Ч/Б"}},
    {UIStringId::BWDocument, {"黑白文档", "黑白文件", "B/W document", "白黒文書", "흑백 문서", "Ч/Б документ"}},
    {UIStringId::BWDither, {"黑白抖动", "黑白抖動", "B/W dither", "白黒ディザ", "흑백 디더", "Ч/Б с дизерингом"}},
    {UIStringId::Start, {"开始处理", "開始處理", "Start", "開始", "시작", "Начать"}},
    {UIStringId::Cancel, {"取消", "取消", "Cancel", "キャンセル", "취소", "Отмена"}},
    {UIStringId::OutputFolder, {"输出目录", "輸出資料夾", "Output folder", "出力先フォルダー", "출력 폴더", "Папка вывода"}},
    {UIStringId::ChooseFolder, {"选择目录", "選擇資料夾", "Choose folder", "フォルダーを選択", "폴더 선택", "Выбрать папку"}},
    {UIStringId::SameFolderAsSource, {"与源文件同目录", "與來源檔案同資料夾", "Same folder as source", "元ファイルと同じ場所", "원본과 같은 폴더", "Рядом с исходным файлом"}},
    {UIStringId::NamePrefix, {"重命名前缀", "重新命名前綴", "Name prefix", "名前の接頭辞", "이름 접두사", "Префикс имени"}},
    {UIStringId::NoRotation, {"不旋转", "不旋轉", "No rotation", "回転なし", "회전 없음", "Без поворота"}},
    {UIStringId::Clockwise90Option, {"顺时针90°", "順時針90°", "90° clockwise", "時計回り90°", "시계 방향 90°", "90° по часовой"}},
    {UIStringId::CounterClockwise90Option, {"逆时针90°", "逆時針90°", "90° counter-clockwise", "反時計回り90°", "시계 반대 90°", "90° против часовой"}},
    {UIStringId::FlipHorizontal, {"水平翻转", "水平翻轉", "Flip horizontal", "左右反転", "좌우 반전", "Отразить по горизонтали"}},
    {UIStringId::FlipVertical, {"垂直翻转", "垂直翻轉", "Flip vertical", "上下反転", "상하 반전", "Отразить по вертикали"}},
    {UIStringId::OverwriteExisting, {"覆盖已有文件", "覆蓋既有檔案", "Overwrite existing", "既存ファイルを上書き", "기존 파일 덮어쓰기", "Перезаписывать существующие"}},
    {UIStringId::SelectFilesFirst, {"请先选择要处理的文件", "請先選擇要處理的檔案", "Select files first", "処理するファイルを選択してください", "먼저 파일을 선택하세요", "Сначала выберите файлы"}},
    {UIStringId::Processing, {"正在处理...", "正在處理...", "Processing...", "処理中...", "처리 중...", "Обработка..."}},
    {UIStringId::DoneOkSkippedFailed, {"完成：成功 {}，跳过 {}，失败 {}", "完成：成功 {}，跳過 {}，失敗 {}", "Done: {} ok, {} skipped, {} failed", "完了: 成功 {}、スキップ {}、失敗 {}", "완료: 성공 {}, 건너뜀 {}, 실패 {}", "Готово: успешно {}, пропущено {}, ошибок {}"}},
    {UIStringId::ChooseOutputFormat, {"选择输出文件格式", "選擇輸出檔案格式", "Choose output format", "出力形式を選択", "출력 형식을 선택", "Выберите формат вывода"}},
    {UIStringId::Task, {"任务", "任務", "Task", "タスク", "작업", "Задача"}},
    {UIStringId::ApplyAdjustments, {"应用图像调整", "套用影像調整", "Apply adjustments", "画像調整を適用", "이미지 조정 적용", "Применить коррекции"}},
    {UIStringId::ColorMode, {"颜色模式", "色彩模式", "Color mode", "カラーモード", "색상 모드", "Цветовой режим"}},
    {UIStringId::Brightness, {"亮度", "亮度", "Brightness", "明るさ", "밝기", "Яркость"}},
    {UIStringId::Contrast, {"对比度", "對比度", "Contrast", "コントラスト", "대비", "Контраст"}},

    // —— 图像编辑与标注（使用具名 ID，可按功能分组）——
    {UIStringId::ImageEditor, {"图像编辑与标注", "圖像編輯與標註", "Image editor", "画像編集・注釈", "이미지 편집·주석", "Редактор изображений"}},
    {UIStringId::Tool, {"工具", "工具", "Tool", "ツール", "도구", "Инструмент"}},
    {UIStringId::Rectangle, {"矩形", "矩形", "Rectangle", "矩形", "사각형", "Прямоугольник"}},
    {UIStringId::Ellipse, {"椭圆", "橢圓", "Ellipse", "楕円", "타원", "Эллипс"}},
    {UIStringId::Arrow, {"箭头", "箭頭", "Arrow", "矢印", "화살표", "Стрелка"}},
    {UIStringId::Line, {"直线", "直線", "Line", "直線", "직선", "Линия"}},
    {UIStringId::Pen, {"画笔", "畫筆", "Pen", "ペン", "펜", "Кисть"}},
    {UIStringId::Mosaic, {"马赛克", "馬賽克", "Mosaic", "モザイク", "모자이크", "Мозаика"}},
    {UIStringId::Text, {"文字", "文字", "Text", "テキスト", "텍스트", "Текст"}},
    {UIStringId::Crop, {"裁剪", "裁剪", "Crop", "切り抜き", "자르기", "Обрезка"}},
    {UIStringId::Color2, {"颜色", "顏色", "Color", "色", "색상", "Цвет"}},
    {UIStringId::Width1, {"线宽", "線寬", "Width", "線幅", "선 굵기", "Толщина"}},
    {UIStringId::FontSize, {"字号", "字號", "Font size", "文字サイズ", "글자 크기", "Размер шрифта"}},
    {UIStringId::Filled, {"填充图形", "填滿圖形", "Filled", "塗りつぶし", "채우기", "Заливка"}},
    {UIStringId::Undo, {"撤销", "復原", "Undo", "元に戻す", "실행 취소", "Отменить"}},
    {UIStringId::Redo, {"重做", "重做", "Redo", "やり直し", "다시 실행", "Повторить"}},
    {UIStringId::Edit, {"编辑", "編輯", "Edit", "編集", "편집", "Правка"}},
    {UIStringId::Invert, {"反相", "反相", "Invert", "階調の反転", "반전", "Инверсия"}},
    {UIStringId::SaveAs, {"另存为", "另存新檔", "Save as", "名前を付けて保存", "다른 이름으로 저장", "Сохранить как"}},
    {UIStringId::Copy, {"复制", "複製", "Copy", "コピー", "복사", "Копировать"}},
    {UIStringId::Overwrite, {"覆盖原文件", "覆蓋原檔案", "Overwrite", "上書き保存", "원본 덮어쓰기", "Перезаписать"}},
    {UIStringId::CopiedToClipboard, {"已复制到剪贴板", "已複製到剪貼簿", "Copied to clipboard", "クリップボードにコピーしました", "클립보드에 복사됨", "Скопировано в буфер обмена"}},
    {UIStringId::Saved, {"已保存", "已儲存", "Saved", "保存しました", "저장됨", "Сохранено"}},
    {UIStringId::SaveFailed, {"保存失败", "儲存失敗", "Save failed", "保存に失敗しました", "저장 실패", "Не удалось сохранить"}},
    {UIStringId::DragToDrawCtrl, {"在图像上拖动绘制，Ctrl+Z 撤销", "在圖像上拖曳繪製，Ctrl+Z 復原",
     "Drag to draw, Ctrl+Z to undo",
     "ドラッグで描画、Ctrl+Z で元に戻す",
     "드래그로 그리기, Ctrl+Z 실행 취소", "Рисуйте перетаскиванием, Ctrl+Z — отменить"}},
    {UIStringId::TextEnterToPlace, {"文字内容（回车放置）", "文字內容（Enter 放置）", "Text (Enter to place)", "テキスト（Enter で配置）", "텍스트 (Enter로 배치)", "Текст (Enter — разместить)"}},
    {UIStringId::Done, {"完成", "完成", "Done", "完了", "완료", "Готово"}},
    {UIStringId::Discard, {"放弃修改", "放棄修改", "Discard", "変更を破棄", "변경 사항 버리기", "Отменить изменения"}},
    {UIStringId::SelectAnAreaOn, {"未选中区域，请先在图像上框选", "未選取區域，請先在圖像上框選", "Select an area on the image first",
     "先に画像上で範囲を選択してください", "먼저 이미지에서 영역을 선택하세요", "Область не выбрана — сначала выделите её на изображении"}},
    {UIStringId::ApplyCrop, {"应用裁剪", "套用裁剪", "Apply crop", "切り抜きを適用", "자르기 적용", "Применить обрезку"}},
    {UIStringId::Forward, {"顺序", "順序", "Forward", "順方向", "순방향", "По порядку"}},
    {UIStringId::Backward, {"逆序", "逆序", "Backward", "逆方向", "역방향", "В обратном порядке"}},
    {UIStringId::Random, {"随机", "隨機", "Random", "ランダム", "무작위", "Случайно"}},
    {UIStringId::Close, {"关闭", "關閉", "Close", "閉じる", "닫기", "Закрыть"}},
    {UIStringId::Digits, {"序号位数", "序號位數", "Digits", "桁数", "자릿수", "Разрядность номера"}},
    {UIStringId::Print2, {"打印", "列印", "Print", "印刷", "인쇄", "Печать"}},

    // —— 帮助页标题与旧版正文（旧版正文 ID 保持兼容；分类帮助单独编号）——
    {UIStringId::ShortcutsAndControls, {"快捷键与操作", "快速鍵與操作", "Shortcuts and controls", "ショートカットと操作", "단축키와 조작", "Горячие клавиши и управление"}},
    {UIStringId::WheelZoomMiddleEXIF, {"滚轮：缩放　　中键：EXIF 信息　　右键：菜单　　左键拖动：平移\n"
     "窗口左右边缘：上一张 / 下一张　　窗口四角：旋转 / 打印 / 设置\n"
     "Ctrl+O 打开　　Ctrl+B 批量处理　　Ctrl+E 编辑与标注\n"
     "Ctrl+S 保存动图帧　　Ctrl+C 复制图像　　Ctrl+P 打印　　Ctrl+W 退出\n"
     "Q / E 旋转　　A / W / S / D 平移　　F / F11 全屏　　P 幻灯片播放\n"
     "J / K / L 动图上一帧 / 暂停 / 下一帧　　ESC 退出",
     "滚輪：縮放　　中鍵：EXIF 資訊　　右鍵：選單　　左鍵拖曳：平移\n"
     "視窗左右邊緣：上一張 / 下一張　　視窗四角：旋轉 / 列印 / 設定\n"
     "Ctrl+O 開啟　　Ctrl+B 批次處理　　Ctrl+E 編輯與標註\n"
     "Ctrl+S 儲存動圖影格　　Ctrl+C 複製影像　　Ctrl+P 列印　　Ctrl+W 結束\n"
     "Q / E 旋轉　　A / W / S / D 平移　　F / F11 全螢幕　　P 幻燈片播放\n"
     "J / K / L 動圖上一格 / 暫停 / 下一格　　ESC 結束",
     "Wheel: zoom    Middle: EXIF    Right: menu    Left drag: pan\n"
     "Window edges: previous / next    Window corners: rotate / print / settings\n"
     "Ctrl+O open    Ctrl+B batch    Ctrl+E edit and annotate\n"
     "Ctrl+S save frames    Ctrl+C copy image    Ctrl+P print    Ctrl+W quit\n"
     "Q / E rotate    A / W / S / D pan    F / F11 fullscreen    P slideshow\n"
     "J / K / L frame step / pause / next    ESC quit",
     "ホイール：ズーム　　中ボタン：EXIF　　右ボタン：メニュー　　左ドラッグ：移動\n"
     "ウィンドウ左右端：前/次の画像　　四隅：回転 / 印刷 / 設定\n"
     "Ctrl+O 開く　　Ctrl+B バッチ処理　　Ctrl+E 編集と注釈\n"
     "Ctrl+S フレーム保存　　Ctrl+C 画像をコピー　　Ctrl+P 印刷　　Ctrl+W 終了\n"
     "Q / E 回転　　A / W / S / D 移動　　F / F11 全画面　　P スライドショー\n"
     "J / K / L コマ送り / 一時停止 / 次へ　　ESC 終了",
     "휠: 확대/축소　　가운데: EXIF　　오른쪽: 메뉴　　왼쪽 드래그: 이동\n"
     "창 좌우 가장자리: 이전 / 다음　　창 네 모서리: 회전 / 인쇄 / 설정\n"
     "Ctrl+O 열기　　Ctrl+B 일괄 처리　　Ctrl+E 편집 및 주석\n"
     "Ctrl+S 프레임 저장　　Ctrl+C 이미지 복사　　Ctrl+P 인쇄　　Ctrl+W 종료\n"
     "Q / E 회전　　A / W / S / D 이동　　F / F11 전체 화면　　P 슬라이드쇼\n"
     "J / K / L 프레임 이동 / 일시정지 / 다음　　ESC 종료", "Колесо: масштаб　　Средняя кнопка: EXIF　　Правая кнопка: меню　　ЛКМ с перетаскиванием: панорама\nКрая окна: предыдущее / следующее　　Углы окна: поворот / печать / настройки\nCtrl+O открыть　　Ctrl+B пакетная обработка　　Ctrl+E редактор и аннотации\nCtrl+S сохранить кадры　　Ctrl+C копировать изображение　　Ctrl+P печать　　Ctrl+W выход\nQ / E поворот　　A / W / S / D панорама　　F / F11 полный экран　　P слайд-шоу\nJ / K / L кадр назад / пауза / кадр вперёд　　ESC выход"}},

    // —— 批量处理：缩放任务（使用具名 ID，可按功能分组）——
    {UIStringId::Scale, {"缩放", "縮放", "Scale", "サイズ変更", "크기 조정", "Масштаб"}},
    {UIStringId::ResizeMode, {"缩放方式", "縮放方式", "Resize mode", "サイズ変更方法", "크기 조정 방식", "Способ масштабирования"}},
    {UIStringId::ByPercent, {"按百分比", "按百分比", "By percent", "パーセント指定", "백분율 지정", "По процентам"}},
    {UIStringId::ByWidth, {"按宽度", "按寬度", "By width", "幅を指定", "너비 지정", "По ширине"}},
    {UIStringId::ByHeight, {"按高度", "按高度", "By height", "高さを指定", "높이 지정", "По высоте"}},
    {UIStringId::CustomSize, {"自定义宽高", "自訂寬高", "Custom size", "サイズを指定", "사용자 지정 크기", "Свои размеры"}},
    {UIStringId::MaxLongEdge, {"限制长边", "限制長邊", "Max long edge", "長辺を制限", "긴 변 제한", "Ограничить длинную сторону"}},
    {UIStringId::Percent, {"百分比", "百分比", "Percent", "パーセント", "백분율", "Проценты"}},
    {UIStringId::Width2, {"宽度", "寬度", "Width", "幅", "너비", "Ширина"}},
    {UIStringId::Height, {"高度", "高度", "Height", "高さ", "높이", "Высота"}},
    {UIStringId::LongEdge, {"长边", "長邊", "Long edge", "長辺", "긴 변", "Длинная сторона"}},
    {UIStringId::Resampling, {"缩放算法", "縮放演算法", "Resampling", "補間方法", "보간 방식", "Интерполяция"}},
    {UIStringId::Auto, {"自动", "自動", "Auto", "自動", "자동", "Авто"}},
    {UIStringId::Nearest, {"最近邻", "最近鄰", "Nearest", "最近傍", "최근접", "Ближайший сосед"}},
    {UIStringId::Bilinear, {"双线性", "雙線性", "Bilinear", "バイリニア", "양선형", "Билинейная"}},
    {UIStringId::Area, {"面积平均", "面積平均", "Area", "面積平均", "영역 평균", "Усреднение площади"}},
    {UIStringId::Cubic, {"三次插值", "三次插值", "Cubic", "三次補間", "3차 보간", "Кубическая"}},
    {UIStringId::Preview, {"预览", "預覽", "Preview", "プレビュー", "미리보기", "Предпросмотр"}},
    {UIStringId::Loading1, {"读取中...", "讀取中...", "Loading...", "読み込み中...", "불러오는 중...", "Загрузка..."}},
    {UIStringId::CannotReadThisImage, {"无法读取该图像", "無法讀取該影像", "Cannot read this image", "この画像を読み込めません", "이 이미지를 읽을 수 없습니다", "Не удалось прочитать изображение"}},
    {UIStringId::ShowNavigator, {"显示鸟瞰图", "顯示鳥瞰圖", "Show navigator", "ナビゲーターを表示", "내비게이터 표시", "Показывать навигатор"}},
    {UIStringId::ThumbnailCache, {"缩略图缓存", "縮圖快取", "Thumbnail cache", "サムネイルキャッシュ", "썸네일 캐시", "Кэш миниатюр"}},
    {UIStringId::ClearCache, {"清理缓存", "清除快取", "Clear cache", "キャッシュを削除", "캐시 지우기", "Очистить кэш"}},
    {UIStringId::Clearing, {"正在清理...", "正在清除...", "Clearing...", "削除中...", "지우는 중...", "Очистка..."}},
    {UIStringId::ThumbnailCacheCleared, {"已清理缩略图缓存", "已清除縮圖快取", "Thumbnail cache cleared", "サムネイルキャッシュを削除しました", "썸네일 캐시를 지웠습니다", "Кэш миниатюр очищен"}},
    {UIStringId::CouldNotClearCache, {"缓存清理失败，请检查目录是否可写", "快取清除失敗，請檢查目錄是否可寫入", "Could not clear cache. Check folder permissions.", "削除できません。フォルダーの書き込み権限を確認してください", "캐시를 지울 수 없습니다. 폴더 쓰기 권한을 확인하세요", "Не удалось очистить кэш. Проверьте права на папку."}},
    {UIStringId::CacheFolderIsNot, {"缓存目录不可写，仅使用内存缓存", "快取目錄無法寫入，僅使用記憶體快取", "Cache folder is not writable; using memory only", "保存先に書き込めないため、メモリのみ使用します", "캐시 폴더에 쓸 수 없어 메모리만 사용합니다", "Папка кэша недоступна для записи; кэш только в памяти"}},
    {UIStringId::UnsupportedFormat, {"不支持此格式", "不支援此格式", "Unsupported format", "対応していない形式", "지원하지 않는 형식", "Формат не поддерживается"}},
    {UIStringId::ImageDecodingFailed, {"图像解码失败", "圖像解碼失敗", "Image decoding failed", "画像のデコードに失敗", "이미지 디코딩 실패", "Не удалось декодировать изображение"}},
    {UIStringId::FileCannotBeOpened, {"文件无法打开", "檔案無法開啟", "File cannot be opened", "ファイルを開けません", "파일을 열 수 없습니다", "Не удалось открыть файл"}},
    {UIStringId::ThisIsNotA, {"不是支持的图像文件，或该格式尚未支持", "不是支援的圖像檔案，或該格式尚未支援", "This is not a supported image file", "サポートされていない画像ファイルです", "지원되는 이미지 파일이 아닙니다", "Это не поддерживаемый файл изображения"}},
    {UIStringId::TheFileIsCorrupted, {"文件数据已损坏，或解码器无法解析", "檔案資料已損毀，或解碼器無法解析", "The file is corrupted, or the decoder cannot parse it", "ファイルが破損しているか、デコーダーが解釈できません", "파일이 손상되었거나 디코더가 해석할 수 없습니다", "Файл повреждён или не может быть разобран декодером"}},
    {UIStringId::TheFileDoesNot, {"文件不存在，或无法读取", "檔案不存在，或無法讀取", "The file does not exist or cannot be read", "ファイルが存在しないか、読み取れません", "파일이 없거나 읽을 수 없습니다", "Файл не существует или недоступен для чтения"}},
    {UIStringId::SupportedImageFormats, {"支持的图片格式", "支援的圖片格式", "Supported image formats", "対応している画像形式", "지원하는 이미지 형식", "Поддерживаемые форматы"}},
    {UIStringId::Common, {"常见", "常見", "Common", "よく使う形式", "일반", "Популярные"}},
    {UIStringId::Video, {"视频", "影片", "Video", "動画", "동영상", "Видео"}},
    {UIStringId::OpenImage, {"打开图片", "開啟圖片", "Open Image", "画像を開く", "이미지 열기", "Открыть изображение"}},
    {UIStringId::NetdiskDistributionExtractionCode, {"网盘分发（提取码均为 6666）", "網盤分發（提取碼均為 6666）", "Netdisk distribution (extraction code: 6666)", "ネットディスク配布（抽出コードはすべて 6666）", "클라우드 배포(추출 코드 모두 6666)", "Облачные диски (код извлечения: 6666)"}},
    {UIStringId::Links, {"相关链接", "相關連結", "Links", "リンク", "링크", "Ссылки"}},
    {UIStringId::ALightweightNativeImage, {"Windows 轻量原生看图工具：支持大量静态图、动图、RAW 与实况照片，具备 EXIF 信息、打印、编辑标注、批量处理与文件关联。",
     "Windows 輕量原生看圖工具：支援大量靜態圖、動圖、RAW 與實況照片，具備 EXIF 資訊、列印、編輯標註、批次處理與檔案關聯。",
     "A lightweight native image viewer for Windows: supports a wide range of still images, animations, RAW and Live Photos, with EXIF details, printing, editing & annotation, batch processing and file associations.",
     "Windows 向けの軽量ネイティブ画像ビューアー。多数の静止画・アニメーション・RAW・ライブフォトに対応し、EXIF 情報、印刷、編集・注釈、バッチ処理、ファイル関連付けを備えます。",
     "Windows용 가벼운 네이티브 이미지 뷰어입니다. 다양한 정지 이미지, 애니메이션, RAW, 라이브 포토를 지원하며 EXIF 정보, 인쇄, 편집·주석, 일괄 처리, 파일 연결 기능을 제공합니다.",
     "Лёгкая нативная программа просмотра изображений для Windows: поддерживает множество статических изображений, анимаций, RAW и «живых» фото, а также EXIF, печать, редактирование и аннотации, пакетную обработку и связывание файлов."}},
    {UIStringId::License, {"开源许可", "開源授權", "License", "ライセンス", "라이선스", "Лицензия"}},
    {UIStringId::OpenSourceComponents, {"开源组件", "開源元件", "Open-source components", "オープンソースコンポーネント", "오픈소스 구성 요소", "Компоненты с открытым исходным кодом"}},
    {UIStringId::PlayLivePhotoSound, {"实况自动播放声音", "實況自動播放聲音", "Play Live Photo sound automatically", "ライブフォトの自動再生で音を出す", "라이브 포토 자동 재생 시 소리 재생", "Звук при автовоспроизведении «живых» фото"}},
    {UIStringId::LIVE, {"实况", "實況", "LIVE", "ライブ", "라이브", "LIVE"}},
    {UIStringId::Normal, {"正常", "正常", "Normal", "標準", "정상", "Нормально"}}, // EXIF 方向：正常
    {UIStringId::Rotate90Counterclockwise, {"逆时针旋转90°", "逆時針旋轉 90°", "Rotate 90° counterclockwise", "反時計回りに 90° 回転", "시계 반대 방향으로 90° 회전", "Повернуть на 90° против часовой"}}, // EXIF 方向（与宽表 10 同文）
    {UIStringId::Rotate90Clockwise, {"顺时针旋转90°", "順時針旋轉 90°", "Rotate 90° clockwise", "時計回りに 90° 回転", "시계 방향으로 90° 회전", "Повернуть на 90° по часовой"}}, // EXIF 方向（与宽表 11 同文）
    {UIStringId::Rotate180, {"旋转180°", "旋轉 180°", "Rotate 180°", "180° 回転", "180° 회전", "Повернуть на 180°"}}, // EXIF 方向（与宽表 12 同文）
    {UIStringId::Rename2, {"重命名", "重新命名", "Rename", "名前を変更", "이름 바꾸기", "Переименовать"}},
    {UIStringId::OK, {"确定", "確定", "OK", "OK", "확인", "OK"}},
    {UIStringId::InvalidNameEmptyIllegal, {"名称无效：不能为空、含非法字符（\\ / : * ? \" < > |）、以点或空格结尾、是保留设备名或过长", "名稱無效：不能為空、含非法字元（\\ / : * ? \" < > |）、以點或空格結尾、是保留裝置名稱或過長", "Invalid name: empty, illegal characters (\\ / : * ? \" < > |), trailing dot/space, reserved device name, or too long", "無効な名前です：空、使用できない文字（\\ / : * ? \" < > |）、末尾のドット/空白、予約されたデバイス名、または長すぎます", "이름이 올바르지 않습니다: 비어 있음, 사용할 수 없는 문자(\\ / : * ? \" < > |), 끝의 점/공백, 예약된 장치 이름 또는 너무 긴 이름", "Недопустимое имя: пусто, запрещённые символы (\\ / : * ? \" < > |), точка или пробел в конце, зарезервированное имя устройства или слишком длинное"}},
    {UIStringId::AFileWithThis, {"同名文件已存在", "同名檔案已存在", "A file with this name already exists", "同名のファイルが既に存在します", "같은 이름의 파일이 이미 있습니다", "Файл с таким именем уже существует"}},
    {UIStringId::ChooseTargetFolder, {"选择目标文件夹", "選擇目標資料夾", "Choose target folder", "保存先フォルダーを選択", "대상 폴더 선택", "Выберите папку назначения"}},
    {UIStringId::Loading2, {"加载中", "載入中", "Loading", "読み込み中", "불러오는 중", "Загрузка"}},
    {UIStringId::SortBy, {"排序方式", "排序方式", "Sort by", "並べ替え", "정렬 기준", "Сортировка"}},
    {UIStringId::Name, {"名称", "名稱", "Name", "名前", "이름", "Имя"}},
    {UIStringId::DateModified, {"修改时间", "修改時間", "Date modified", "更新日時", "수정한 날짜", "Дата изменения"}},
    {UIStringId::SortByFileSize, {"文件大小", "檔案大小", "File size", "ファイルサイズ", "파일 크기", "Размер файла"}},
    {UIStringId::StopAtLastImage, {"到最后一张时停住", "到最後一張時停住", "Stop at last image", "最後の画像で停止", "마지막 이미지에서 멈춤", "Останавливаться на последнем"}},
    {UIStringId::BlackBackgroundInFullscreen, {"全屏时使用纯黑背景", "全螢幕時使用純黑背景", "Black background in fullscreen", "全画面時は黒背景", "전체 화면에서 검은 배경", "Чёрный фон в полноэкранном режиме"}},
    {UIStringId::SmoothEnlargedImages, {"放大时平滑插值", "放大時平滑插值", "Smooth enlarged images", "拡大時に滑らかに補間", "확대 시 부드럽게 보간", "Сглаживание при увеличении"}}, // （仅控制200%及以上的放大；低于200%强制平滑，100%点对点）
    {UIStringId::Audio, {"音频", "音訊", "Audio", "オーディオ", "오디오", "Аудио"}}, // （播放器里纯音频文件的占位画面标题）
    {UIStringId::Duration, {"时长", "時長", "Duration", "再生時間", "재생 시간", "Длительность"}}, // （播放器信息面板）
    {UIStringId::Format, {"格式", "格式", "Format", "フォーマット", "형식", "Формат"}},
    {UIStringId::TotalBitRate, {"总码率", "總位元率", "Total bit rate", "総ビットレート", "전체 비트레이트", "Общий битрейт"}},
    {UIStringId::StartNumber, {"起始序号", "起始序號", "Start number", "開始番号", "시작 번호", "Начальный номер"}}, // （批量处理·重命名的序号起点，不再借用「开始处理」70）
    {UIStringId::HardwareVideoDecoding, {"视频硬件解码", "影片硬體解碼", "Hardware video decoding", "動画のハードウェアデコード", "동영상 하드웨어 디코딩", "Аппаратное декодирование видео"}}, // （设置页：允许视频硬件解码）
    {UIStringId::FineTuneWithWheel, {"滚轮可微调", "滾輪可微調", "Fine-tune with wheel", "ホイールで微調整", "휠로 미세 조정", "Точная настройка колёсиком"}}, // （打印预览滑块右侧提示）
    {UIStringId::FindMouseControlsAnd, {"按操作场景查找鼠标手势与快捷键。", "依操作情境查找滑鼠手勢與快速鍵。", "Find mouse controls and shortcuts by task.", "操作別にマウス操作とショートカットを確認できます。", "작업별 마우스 조작과 단축키를 확인하세요.", "Действия мышью и сочетания клавиш по задачам."}},
    {UIStringId::BrowseImages, {"浏览图片", "瀏覽圖片", "Browse images", "画像を見る", "이미지 탐색", "Просмотр"}},
    {UIStringId::FilesTools, {"文件与工具", "檔案與工具", "Files & tools", "ファイルとツール", "파일 및 도구", "Файлы и инструменты"}},
    {UIStringId::Playback, {"播放控制", "播放控制", "Playback", "再生操作", "재생 조작", "Воспроизведение"}},
    {UIStringId::MouseControls, {"鼠标操作", "滑鼠操作", "Mouse controls", "マウス操作", "마우스 조작", "Действия мышью"}},
    {UIStringId::KeyboardShortcuts, {"键盘快捷键", "鍵盤快速鍵", "Keyboard shortcuts", "キーボード操作", "키보드 단축키", "Сочетания клавиш"}},
    {UIStringId::AnimationsLivePhotos, {"动图与实况照片", "動圖與實況照片", "Animations & Live Photos", "アニメーションとライブフォト", "애니메이션 및 라이브 포토", "Анимация и «живые» фото"}},
    {UIStringId::VideoAudioPlayer, {"视频与音频播放器", "影片與音訊播放器", "Video & audio player", "動画・音声プレーヤー", "동영상 및 오디오 플레이어", "Видео- и аудиоплеер"}},
    {UIStringId::ZoomAroundThePointer, {"以光标位置为中心缩放\t图像区域滚轮\n平移图片\t按住左键拖动\n上一张 / 下一张\t左右边缘单击或滚轮\n显示图像信息（EXIF）\t中键单击\n打开功能菜单\t右键单击\n切换全屏\t双击图像\n向左 / 向右旋转\t左上角 / 右上角\n打印 / 设置\t左下角 / 右下角",
     "以游標位置為中心縮放\t影像區域滾輪\n平移圖片\t按住左鍵拖曳\n上一張 / 下一張\t左右邊緣點擊或滾輪\n顯示影像資訊（EXIF）\t中鍵點擊\n開啟功能選單\t右鍵點擊\n切換全螢幕\t雙擊影像\n向左 / 向右旋轉\t左上角 / 右上角\n列印 / 設定\t左下角 / 右下角",
     "Zoom around the pointer\tWheel over image\nPan the image\tLeft-button drag\nPrevious / next image\tClick or wheel at side edges\nShow image info (EXIF)\tMiddle click\nOpen the context menu\tRight click\nToggle fullscreen\tDouble click image\nRotate left / right\tTop-left / top-right corner\nPrint / settings\tBottom-left / bottom-right corner",
     "カーソル位置を中心にズーム\t画像上でホイール\n画像を移動\t左ボタンでドラッグ\n前 / 次の画像\t左右端でクリック・ホイール\n画像情報（EXIF）を表示\t中ボタンクリック\nメニューを開く\t右クリック\n全画面を切り替え\t画像をダブルクリック\n左 / 右に回転\t左上 / 右上の隅\n印刷 / 設定\t左下 / 右下の隅",
     "포인터를 중심으로 확대/축소\t이미지 위에서 휠\n이미지 이동\t왼쪽 버튼으로 드래그\n이전 / 다음 이미지\t좌우 가장자리 클릭 또는 휠\n이미지 정보(EXIF) 표시\t가운데 클릭\n메뉴 열기\t오른쪽 클릭\n전체 화면 전환\t이미지 두 번 클릭\n왼쪽 / 오른쪽 회전\t왼쪽 위 / 오른쪽 위 모서리\n인쇄 / 설정\t왼쪽 아래 / 오른쪽 아래 모서리",
     "Масштаб у указателя\tКолесо над изображением\nПеремещение изображения\tПеретаскивание левой кнопкой\nПредыдущее / следующее фото\tЩелчок или колесо у краёв\nИнформация EXIF\tСредняя кнопка\nКонтекстное меню\tПравая кнопка\nПолный экран\tДвойной щелчок\nПоворот влево / вправо\tВерхний левый / правый угол\nПечать / настройки\tНижний левый / правый угол"}},
    {UIStringId::PreviousNextImagePgup, {"上一张 / 下一张\t← / →|PgUp / PgDn|[ / ]\n第一张 / 最后一张\tHome / End\n放大 / 缩小\t↑ / ↓|+ / -\n原始尺寸 / 适应窗口\t5\n向左 / 向右旋转\tQ / E\n平移图片\tW A S D\n显示图像信息（EXIF）\tI|Tab\n切换全屏\tF|F11\n退出全屏 / 退出软件\tEsc\n开始 / 停止幻灯片\tP",
     "上一張 / 下一張\t← / →|PgUp / PgDn|[ / ]\n第一張 / 最後一張\tHome / End\n放大 / 縮小\t↑ / ↓|+ / -\n原始尺寸 / 適應視窗\t5\n向左 / 向右旋轉\tQ / E\n平移圖片\tW A S D\n顯示影像資訊（EXIF）\tI|Tab\n切換全螢幕\tF|F11\n離開全螢幕 / 結束程式\tEsc\n開始 / 停止幻燈片\tP",
     "Previous / next image\t← / →|PgUp / PgDn|[ / ]\nFirst / last image\tHome / End\nZoom in / out\t↑ / ↓|+ / -\nActual size / fit window\t5\nRotate left / right\tQ / E\nPan the image\tW A S D\nShow image info (EXIF)\tI|Tab\nToggle fullscreen\tF|F11\nExit fullscreen / quit\tEsc\nStart / stop slideshow\tP",
     "前 / 次の画像\t← / →|PgUp / PgDn|[ / ]\n最初 / 最後の画像\tHome / End\n拡大 / 縮小\t↑ / ↓|+ / -\n原寸 / ウィンドウに合わせる\t5\n左 / 右に回転\tQ / E\n画像を移動\tW A S D\n画像情報（EXIF）を表示\tI|Tab\n全画面を切り替え\tF|F11\n全画面を解除 / 終了\tEsc\nスライドショー開始 / 停止\tP",
     "이전 / 다음 이미지\t← / →|PgUp / PgDn|[ / ]\n첫 / 마지막 이미지\tHome / End\n확대 / 축소\t↑ / ↓|+ / -\n원본 크기 / 창에 맞춤\t5\n왼쪽 / 오른쪽 회전\tQ / E\n이미지 이동\tW A S D\n이미지 정보(EXIF) 표시\tI|Tab\n전체 화면 전환\tF|F11\n전체 화면 종료 / 앱 종료\tEsc\n슬라이드쇼 시작 / 중지\tP",
     "Предыдущее / следующее фото\t← / →|PgUp / PgDn|[ / ]\nПервое / последнее фото\tHome / End\nУвеличить / уменьшить\t↑ / ↓|+ / -\nИсходный размер / по окну\t5\nПоворот влево / вправо\tQ / E\nПеремещение изображения\tW A S D\nИнформация EXIF\tI|Tab\nПолный экран\tF|F11\nВыйти из полного экрана / приложения\tEsc\nНачать / остановить слайд-шоу\tP"}},
    {UIStringId::OpenAFileCtrl, {"打开文件\tCtrl+O|拖入文件\n复制图像\tCtrl+C\n复制 EXIF 信息\tC\n重命名当前图片\tF2|Ctrl+R\n移到回收站\tDelete\n编辑与标注\tCtrl+E\n打印预览与另存为\tCtrl+P\n批量处理当前目录\tCtrl+B\n将动图逐帧导出为 PNG\tCtrl+S\n帮助\tF1\n退出程序\tCtrl+W",
     "開啟檔案\tCtrl+O|拖入檔案\n複製影像\tCtrl+C\n複製 EXIF 資訊\tC\n重新命名目前圖片\tF2|Ctrl+R\n移至資源回收筒\tDelete\n編輯與標註\tCtrl+E\n列印預覽與另存新檔\tCtrl+P\n批次處理目前目錄\tCtrl+B\n將動圖逐格匯出為 PNG\tCtrl+S\n說明\tF1\n結束程式\tCtrl+W",
     "Open a file\tCtrl+O|Drop a file\nCopy image\tCtrl+C\nCopy EXIF information\tC\nRename current image\tF2|Ctrl+R\nMove to recycle bin\tDelete\nEdit and annotate\tCtrl+E\nPrint preview and Save As\tCtrl+P\nBatch-process current folder\tCtrl+B\nExport animation frames as PNG\tCtrl+S\nHelp\tF1\nQuit the app\tCtrl+W",
     "ファイルを開く\tCtrl+O|ファイルをドロップ\n画像をコピー\tCtrl+C\nEXIF 情報をコピー\tC\n画像の名前を変更\tF2|Ctrl+R\nごみ箱へ移動\tDelete\n編集と注釈\tCtrl+E\n印刷プレビュー・名前を付けて保存\tCtrl+P\n現在のフォルダーを一括処理\tCtrl+B\nアニメーションを PNG 連番で保存\tCtrl+S\nヘルプ\tF1\n終了\tCtrl+W",
     "파일 열기\tCtrl+O|파일 끌어 놓기\n이미지 복사\tCtrl+C\nEXIF 정보 복사\tC\n현재 이미지 이름 바꾸기\tF2|Ctrl+R\n휴지통으로 이동\tDelete\n편집 및 주석\tCtrl+E\n인쇄 미리보기 및 다른 이름으로 저장\tCtrl+P\n현재 폴더 일괄 처리\tCtrl+B\n애니메이션 프레임을 PNG로 저장\tCtrl+S\n도움말\tF1\n앱 종료\tCtrl+W",
     "Открыть файл\tCtrl+O|Перетащить файл\nКопировать изображение\tCtrl+C\nКопировать EXIF\tC\nПереименовать изображение\tF2|Ctrl+R\nПереместить в корзину\tDelete\nРедактор и аннотации\tCtrl+E\nПредпросмотр печати и сохранение\tCtrl+P\nПакетная обработка папки\tCtrl+B\nСохранить кадры анимации в PNG\tCtrl+S\nПомощь\tF1\nВыход\tCtrl+W"}},
    {UIStringId::PauseResumeAnimationK, {"动图暂停 / 继续\tK|Space\n暂停时上一帧 / 下一帧\tJ / L\n实况照片播放 / 停止\tSpace\n重播实况照片并出声\t悬停“实况”角标",
     "動圖暫停 / 繼續\tK|Space\n暫停時上一格 / 下一格\tJ / L\n實況照片播放 / 停止\tSpace\n重播實況照片並播放聲音\t停留於「實況」角標",
     "Pause / resume animation\tK|Space\nPrevious / next frame while paused\tJ / L\nPlay / stop a Live Photo\tSpace\nReplay Live Photo with sound\tHover the LIVE badge",
     "アニメーションの一時停止 / 再開\tK|Space\n一時停止中に前 / 次のコマ\tJ / L\nライブフォトの再生 / 停止\tSpace\nライブフォトを音付きで再生\tライブ表示にカーソルを合わせる",
     "애니메이션 일시정지 / 재개\tK|Space\n일시정지 중 이전 / 다음 프레임\tJ / L\n라이브 포토 재생 / 중지\tSpace\n라이브 포토를 소리와 함께 다시 재생\t라이브 배지에 마우스 올리기",
     "Пауза / продолжение анимации\tK|Space\nКадр назад / вперёд на паузе\tJ / L\nВоспроизвести / остановить «живое» фото\tSpace\nПовторить «живое» фото со звуком\tНавести указатель на LIVE"}},
    {UIStringId::PlayPauseSpaceClick, {"播放 / 暂停\tSpace|单击画面\n后退 / 前进 5 秒\tA / D|← / →\n增大 / 减小音量\tW / S|↑ / ↓|滚轮\n暂停时上一帧 / 下一帧\tA / D|← / →\n开头 / 结尾\tHome / End\n跳转到指定位置\t拖动底部进度条\n显示媒体信息\tI|Tab\n切换全屏\tF|F11|双击画面\n打开其他文件\tCtrl+O\n退出全屏 / 退出播放器\tEsc\n直接退出播放器\tCtrl+W",
     "播放 / 暫停\tSpace|點擊畫面\n後退 / 前進 5 秒\tA / D|← / →\n增大 / 減小音量\tW / S|↑ / ↓|滾輪\n暫停時上一格 / 下一格\tA / D|← / →\n開頭 / 結尾\tHome / End\n跳至指定位置\t拖曳底部進度列\n顯示媒體資訊\tI|Tab\n切換全螢幕\tF|F11|雙擊畫面\n開啟其他檔案\tCtrl+O\n離開全螢幕 / 結束播放器\tEsc\n直接結束播放器\tCtrl+W",
     "Play / pause\tSpace|Click the picture\nSeek back / forward 5 seconds\tA / D|← / →\nVolume up / down\tW / S|↑ / ↓|Wheel\nPrevious / next frame while paused\tA / D|← / →\nBeginning / end\tHome / End\nSeek to a position\tDrag the bottom seek bar\nShow media information\tI|Tab\nToggle fullscreen\tF|F11|Double click\nOpen another file\tCtrl+O\nExit fullscreen / quit the player\tEsc\nQuit directly\tCtrl+W",
     "再生 / 一時停止\tSpace|画面をクリック\n5 秒戻る / 進む\tA / D|← / →\n音量を上げる / 下げる\tW / S|↑ / ↓|ホイール\n一時停止中に前 / 次のコマ\tA / D|← / →\n先頭 / 末尾\tHome / End\n指定位置に移動\t下部のシークバーをドラッグ\nメディア情報を表示\tI|Tab\n全画面を切り替え\tF|F11|ダブルクリック\n別のファイルを開く\tCtrl+O\n全画面を解除 / プレーヤーを終了\tEsc\n直接終了\tCtrl+W",
     "재생 / 일시정지\tSpace|화면 클릭\n5초 뒤로 / 앞으로\tA / D|← / →\n볼륨 높이기 / 낮추기\tW / S|↑ / ↓|휠\n일시정지 중 이전 / 다음 프레임\tA / D|← / →\n처음 / 끝\tHome / End\n지정 위치로 이동\t하단 탐색 막대 드래그\n미디어 정보 표시\tI|Tab\n전체 화면 전환\tF|F11|두 번 클릭\n다른 파일 열기\tCtrl+O\n전체 화면 종료 / 플레이어 종료\tEsc\n바로 종료\tCtrl+W",
     "Воспроизведение / пауза\tSpace|Щелчок по кадру\nНазад / вперёд на 5 секунд\tA / D|← / →\nГромче / тише\tW / S|↑ / ↓|Колесо\nКадр назад / вперёд на паузе\tA / D|← / →\nНачало / конец\tHome / End\nПереход к позиции\tПеретащить шкалу внизу\nИнформация о медиа\tI|Tab\nПолный экран\tF|F11|Двойной щелчок\nОткрыть другой файл\tCtrl+O\nВыйти из полного экрана / плеера\tEsc\nВыйти напрямую\tCtrl+W"}},
    {UIStringId::HoverAtTheBottom, {"把鼠标移到窗口底部，可展开缩略图带；拖动右下角鸟瞰图可快速定位。静态图按空格切下一张，全屏时按 Esc 退出全屏并停止幻灯片，窗口模式下按 Esc 退出软件。",
     "將滑鼠移到視窗底部可展開縮圖列；拖曳右下角鳥瞰圖可快速定位。靜態圖按空白鍵切至下一張，全螢幕時按 Esc 離開全螢幕並停止幻燈片，視窗模式下按 Esc 結束程式。",
     "Hover at the bottom to reveal thumbnails; drag the bottom-right navigator to move around. Space advances a still image. Esc exits fullscreen and stops a slideshow; in windowed mode it quits.",
     "下端にカーソルを合わせるとサムネイル列が開きます。右下のナビゲーターをドラッグして移動できます。静止画では Space で次へ、Esc は全画面を解除してスライドショーを停止し、ウィンドウ表示では終了します。",
     "창 하단에 마우스를 올리면 미리보기 목록이 펼쳐집니다. 오른쪽 아래 탐색기를 드래그해 이동하세요. 정지 이미지는 Space로 다음 장으로 이동하며, Esc는 전체 화면을 종료하고 슬라이드쇼를 중지하며, 창 모드에서는 앱을 종료합니다.",
     "Наведите указатель вниз для миниатюр; перетаскивайте навигатор справа внизу для перемещения. Space открывает следующее фото, Esc выходит из полного экрана и останавливает слайд-шоу; в оконном режиме закрывает приложение."}},
    {UIStringId::InPrintPreviewHover, {"打印预览中，悬停亮度或对比度滑块并滚动，每格微调 1。编辑与标注完成后，可另存为新文件或覆盖原图。关闭当前工具窗口可按 Esc。",
     "列印預覽中，停留於亮度或對比度滑桿並滾動，每格微調 1。編輯與標註完成後，可另存新檔或覆寫原圖。按 Esc 可關閉目前工具視窗。",
     "In print preview, hover a brightness or contrast slider and scroll to adjust by 1. After editing, save a new file or overwrite the original. Esc closes the current tool window.",
     "印刷プレビューでは明るさ・コントラストのスライダー上でホイールを回すと 1 ずつ調整できます。編集後は別名保存や上書きができます。Esc でツール画面を閉じます。",
     "인쇄 미리보기의 밝기 또는 대비 슬라이더에 마우스를 올리고 휠을 돌리면 1씩 조정됩니다. 편집 후 새 파일로 저장하거나 원본을 덮어쓸 수 있습니다. Esc로 도구 창을 닫습니다.",
     "В предпросмотре печати колесо над ползунком яркости или контраста меняет значение на 1. После редактирования сохраните новый файл или замените исходный. Esc закрывает окно инструмента."}},
    {UIStringId::AnimationsAndLivePhotos, {"动图与实况照片在看图窗口中播放；视频与音频使用独立播放器。纯音频的左右键按 5 秒跳转。",
     "動圖與實況照片在看圖視窗中播放；影片與音訊使用獨立播放器。純音訊的左右鍵以 5 秒跳轉。",
     "Animations and Live Photos play in the image viewer. Video and audio open a separate player. For audio, left/right seeks by 5 seconds.",
     "アニメーションとライブフォトは画像画面で再生します。動画・音声は専用プレーヤーで開きます。音声の左右キーは 5 秒単位の移動です。",
     "애니메이션과 라이브 포토는 이미지 창에서 재생되며, 동영상과 오디오는 별도 플레이어에서 열립니다. 오디오의 좌우 키는 5초씩 이동합니다.",
     "Анимация и «живые» фото воспроизводятся в окне просмотра. Видео и аудио открываются в отдельном плеере. Для аудио стрелки перематывают на 5 секунд."}},
    {UIStringId::ReverseWASDPanning, {"WASD平移反向", "WASD平移反向", "Reverse WASD panning", "WASD の移動方向を反転", "WASD 이동 방향 반전", "Обратить перемещение WASD"}}, // （仅影响看图窗口的键盘平移）
    {UIStringId::MediaDecodingFailed, {"媒体解码失败", "媒體解碼失敗", "Media decoding failed", "メディアのデコードに失敗", "미디어 디코딩 실패", "Не удалось декодировать медиа"}},
    {UIStringId::TheFileMayBe, {"文件可能已损坏，或使用了暂不支持的音视频编码。", "檔案可能已損壞，或使用了暫不支援的影音編碼。", "The file may be damaged or use an unsupported audio/video codec.", "ファイルが破損しているか、未対応の音声・動画コーデックを使用している可能性があります。", "파일이 손상되었거나 지원하지 않는 오디오/비디오 코덱을 사용할 수 있습니다.", "Файл может быть повреждён или использовать неподдерживаемый аудио/видеокодек."}},
    {UIStringId::Playlist, {"播放列表", "播放清單", "Playlist", "再生リスト", "재생 목록", "Список воспроизведения"}},
    {UIStringId::RefreshList, {"刷新列表", "重新整理清單", "Refresh list", "リストを更新", "목록 새로 고침", "Обновить список"}},
    {UIStringId::CannotPlaySkipped, {"无法播放，已跳过", "無法播放，已略過", "Cannot play; skipped", "再生できないためスキップしました", "재생할 수 없어 건너뛰었습니다", "Не удалось воспроизвести; пропущено"}},
    {UIStringId::JPEGQuality, {"JPEG 质量", "JPEG 品質", "JPEG quality", "JPEG 品質", "JPEG 품질", "Качество JPEG"}},
    {UIStringId::JPEGWebpQuality, {"JPEG / WebP 质量", "JPEG / WebP 品質", "JPEG / WebP quality", "JPEG / WebP 品質", "JPEG / WebP 품질", "Качество JPEG / WebP"}},
    {UIStringId::HigherQualityUsuallyMeans, {"质量越高，文件通常越大。保存会重新编码，文件大小可能与原图不同。仅影响对应的有损格式。",
     "品質越高，檔案通常越大。儲存時會重新編碼，檔案大小可能與原圖不同。僅影響對應的有損格式。",
     "Higher quality usually means larger files. Saving re-encodes the image, so the size may differ from the original. Only affects the corresponding lossy formats.",
     "品質が高いほど通常はファイルが大きくなります。保存時に再エンコードするため、元のファイルとサイズが異なる場合があります。対象の非可逆形式にのみ適用されます。",
     "품질이 높을수록 일반적으로 파일이 커집니다. 저장 시 다시 인코딩하므로 원본과 크기가 다를 수 있습니다. 해당 손실 형식에만 적용됩니다.",
     "Более высокое качество обычно увеличивает размер файла. При сохранении изображение кодируется заново, поэтому размер может отличаться от исходного. Применяется только к соответствующим форматам с потерями."}},
    {UIStringId::LivePhotoVideoMP4, {"实况原视频 (MP4/MOV)", "實況原影片 (MP4/MOV)", "Live Photo video (MP4/MOV)", "ライブフォト動画 (MP4/MOV)", "라이브 포토 동영상 (MP4/MOV)", "Видео Live Photo (MP4/MOV)"}},
    {UIStringId::ExtractsTheOriginalVideo, {"原样提取视频，保留原格式与声音，不转码；无视频的图片跳过。",
     "原樣擷取影片，保留原格式與聲音，不轉碼；無影片的圖片略過。",
     "Extracts the original video with its format and audio, without re-encoding. Images without video are skipped.",
     "元の形式と音声を保ち、再エンコードせずに動画を抽出します。動画のない画像はスキップします。",
     "재인코딩 없이 원래 형식과 오디오를 유지하여 동영상을 추출합니다. 동영상이 없는 이미지는 건너뜁니다.",
     "Извлекает исходное видео с сохранением формата и звука без перекодирования. Изображения без видео пропускаются."}},
    {UIStringId::SettingBackground, {"正在设置背景…", "正在設定背景…", "Setting background…", "背景を設定中…", "배경 설정 중…", "Установка фона…"}},
    {UIStringId::DesktopWallpaperSet, {"已设置桌面壁纸", "已設定桌面桌布", "Desktop wallpaper set", "デスクトップの壁紙を設定しました", "바탕 화면 배경이 설정되었습니다", "Обои рабочего стола установлены"}},
    {UIStringId::LockScreenBackgroundSet, {"已设置锁屏背景", "已設定鎖定畫面背景", "Lock screen background set", "ロック画面の背景を設定しました", "잠금 화면 배경이 설정되었습니다", "Фон экрана блокировки установлен"}},
    {UIStringId::CheckForUpdates, {"检查更新", "檢查更新", "Check for updates", "更新を確認", "업데이트 확인", "Проверить обновления"}},
    {UIStringId::CheckingForUpdates, {"正在检查更新…", "正在檢查更新…", "Checking for updates…", "更新を確認中…", "업데이트 확인 중…", "Проверка обновлений…"}},
    {UIStringId::NewVersionAvailable, {"发现新版本", "發現新版本", "A new version is available", "新しいバージョンがあります", "새 버전이 있습니다", "Доступна новая версия"}},
    {UIStringId::LatestStableReleaseInstalled, {"已是最新正式版", "已是最新正式版", "You have the latest stable release", "最新の正式版です", "최신 정식 버전입니다", "Установлена последняя стабильная версия"}},
    {UIStringId::YourVersionIsNewer, {"当前版本高于最新正式版", "目前版本高於最新正式版", "Your version is newer than the latest stable release", "現在のバージョンは最新の正式版より新しいです", "현재 버전이 최신 정식 버전보다 높습니다", "Ваша версия новее последней стабильной"}},
    {UIStringId::UpdateCheckFailedRetry, {"检查更新失败，可重试或打开发布页。", "檢查更新失敗，可重試或開啟發佈頁。", "Update check failed. Retry or open the releases page.", "更新の確認に失敗しました。再試行するか、リリースページを開いてください。", "업데이트 확인에 실패했습니다. 다시 시도하거나 릴리스 페이지를 여세요.", "Не удалось проверить обновления. Повторите попытку или откройте страницу выпусков."}},
    {UIStringId::GoToDownload, {"前往下载", "前往下載", "Go to download", "ダウンロードページへ", "다운로드 페이지", "Перейти к загрузке"}},
    {UIStringId::OpenReleasesPage, {"打开发布页", "開啟發佈頁", "Open releases page", "リリースページを開く", "릴리스 페이지 열기", "Открыть страницу выпусков"}},
    {UIStringId::Published, {"发布日期", "發佈日期", "Published", "公開日", "출시일", "Дата выпуска"}},
    {UIStringId::ConnectionSource, {"连接来源", "連線來源", "Connection source", "接続先", "연결 경로", "Источник соединения"}},
    {UIStringId::UpdateCheckCancelled, {"已取消检查", "已取消檢查", "Update check cancelled", "確認をキャンセルしました", "확인을 취소했습니다", "Проверка отменена"}},
    {UIStringId::CancelCheck, {"取消检查", "取消檢查", "Cancel check", "確認をキャンセル", "확인 취소", "Отменить проверку"}},
    {UIStringId::NetworkConnectionFailed, {"网络连接失败", "網路連線失敗", "Network connection failed", "ネットワーク接続に失敗しました", "네트워크 연결 실패", "Ошибка сетевого соединения"}},
    {UIStringId::ConnectionTimedOut, {"连接超时", "連線逾時", "Connection timed out", "接続がタイムアウトしました", "연결 시간 초과", "Время ожидания истекло"}},
    {UIStringId::ServiceDeniedOrRateLimited, {"服务拒绝请求或请求过于频繁，请稍后重试。", "服務拒絕請求或請求過於頻繁，請稍後重試。", "The service denied the request or its rate limit was reached. Try again later.", "リクエストが拒否されたか、回数制限に達しました。後で再試行してください。", "요청이 거부되었거나 요청 한도에 도달했습니다. 나중에 다시 시도하세요.", "Сервис отклонил запрос или превышен лимит. Повторите попытку позже."}},
    {UIStringId::TheServerReturnedAn, {"服务器返回错误", "伺服器回傳錯誤", "The server returned an error", "サーバーがエラーを返しました", "서버 오류", "Сервер вернул ошибку"}},
    {UIStringId::InvalidUpdateInformation, {"更新信息无效", "更新資訊無效", "Invalid update information", "更新情報が無効です", "잘못된 업데이트 정보", "Некорректные сведения об обновлении"}},
    {UIStringId::LatestStableReleaseLabel, {"最新正式版", "最新正式版", "Latest stable release", "最新の正式版", "최신 정식 버전", "Последняя стабильная версия"}},
    {UIStringId::ConnectsOnlyWhenClicked, {"仅在点击时联网。GitHub 连接失败后依次尝试 gh-proxy.com、gh-proxy.org。",
     "僅在點擊時連線。GitHub 連線失敗後依序嘗試 gh-proxy.com、gh-proxy.org。",
     "Connects only when clicked. If GitHub fails, tries gh-proxy.com, then gh-proxy.org.",
     "クリック時のみ接続します。GitHub に接続できない場合は gh-proxy.com、gh-proxy.org の順に試します。",
     "클릭할 때만 연결합니다. GitHub 연결 실패 시 gh-proxy.com, gh-proxy.org 순으로 시도합니다.",
     "Подключение только по нажатию. При сбое GitHub используются gh-proxy.com, затем gh-proxy.org."}},
    {UIStringId::BrowserOpenFailed, {"无法打开浏览器，请手动访问 GitHub 发布页。", "無法開啟瀏覽器，請手動前往 GitHub 發佈頁。", "Could not open the browser. Visit the GitHub releases page manually.", "ブラウザーを開けません。GitHub のリリースページを手動で開いてください。", "브라우저를 열 수 없습니다. GitHub 릴리스 페이지를 직접 방문하세요.", "Не удалось открыть браузер. Откройте страницу выпусков GitHub вручную."}},
};
static_assert(hasEveryIdOnce(UIStringEntries, static_cast<size_t>(UIStringId::Count)),
              "UIStringId IDs must be unique and complete");
constexpr auto UIStringTable = makeLookup(UIStringEntries);

// 供 Win32 API（窗口标题/消息框/右键菜单）使用的独立字符串 ID；与窄表分别维护。
constexpr LocalizedEntry<UIStringWideId> UIStringWideEntries[] = {
    {UIStringWideId::Null, {"NULL", "NULL", "NULL", "NULL", "NULL", "NULL"}},
    {UIStringWideId::Jarkviewer, {"JarkViewer看图", "JarkViewer 看圖", "JarkViewer", "JarkViewer", "JarkViewer", "JarkViewer"}},
    {UIStringWideId::AssociationSuccessful, {"文件关联设置成功！", "檔案關聯設定成功！", "Association successful!", "関連付けを設定しました", "파일 연결을 설정했습니다!", "Ассоциации файлов настроены!"}},
    {UIStringWideId::AssociationFailed, {"文件关联设置失败！", "檔案關聯設定失敗！", "Association failed!", "関連付けの設定に失敗しました", "파일 연결 설정에 실패했습니다!", "Не удалось настроить ассоциации файлов!"}},
    {UIStringWideId::SaveTheCurrentFrame, {"保存当前帧到图像文件", "儲存目前影格到圖像檔案", "Save the current frame to an image file", "現在のフレームを画像ファイルに保存", "현재 프레임을 이미지 파일로 저장", "Сохранить текущий кадр в файл изображения"}},
    {UIStringWideId::BatchSaveEachFrames, {"是否要将此动图或实况图视频的全部帧批量保存到png图片文件？\n\n帧数：", "是否要將此動圖或實況圖影片的全部影格批次儲存為 PNG 圖片檔案？\n\n影格數：", "Batch save each frames of this animated image to PNG image files? \n\nFrames:", "このアニメーション画像（またはライブフォトの動画）の全フレームを PNG 画像として保存しますか？\n\nフレーム数: ", "이 애니메이션(또는 라이브 포토 동영상)의 모든 프레임을 PNG 이미지로 저장할까요?\n\n프레임 수: ", "Сохранить все кадры этого анимированного изображения (или видео Live Photo) в PNG-файлы?\n\nКадров: "}},
    {UIStringWideId::SaveEachFrameTo, {"保存每一帧到原图所在文件夹", "將每一影格儲存到原圖所在資料夾", "Save each frame to the folder containing the current image", "各フレームを元画像と同じフォルダに保存", "각 프레임을 원본 이미지 폴더에 저장", "Сохранить каждый кадр в папку исходного изображения"}},
    {UIStringWideId::MoveTheFollowingFiles, {"确定要将以下文件移至回收站吗？", "確定要將下列檔案移至資源回收筒嗎？", "Move the following files to the recycle bin?", "次のファイルをごみ箱に移動しますか？", "다음 파일을 휴지통으로 이동할까요?", "Переместить следующие файлы в корзину?"}},
    {UIStringWideId::DeletionFailedErrorCode, {"删除失败，错误码", "刪除失敗，錯誤碼", "Deletion failed, error code", "削除に失敗しました。エラーコード", "삭제 실패, 오류 코드", "Не удалось удалить, код ошибки"}},
    {UIStringWideId::FrameByFrame, {"逐帧浏览", "逐格瀏覽", "Frame by frame", "フレーム送り", "프레임 이동", "Покадровый просмотр"}},
    {UIStringWideId::Rotate90Counterclockwise, {"逆时针旋转90°", "逆時針旋轉 90°", "Rotate 90° counterclockwise", "反時計回りに 90° 回転", "시계 반대 방향으로 90° 회전", "Повернуть на 90° против часовой"}},
    {UIStringWideId::Rotate90Clockwise, {"顺时针旋转90°", "順時針旋轉 90°", "Rotate 90° clockwise", "時計回りに 90° 回転", "시계 방향으로 90° 회전", "Повернуть на 90° по часовой"}},
    {UIStringWideId::Rotate180, {"旋转180°", "旋轉 180°", "Rotate 180°", "180° 回転", "180° 회전", "Повернуть на 180°"}},
    {UIStringWideId::WindowCreationFailed, {"窗口创建失败！", "視窗建立失敗！", "Window creation failed!", "ウィンドウの作成に失敗しました", "창 생성 실패!", "Не удалось создать окно!"}},
    {UIStringWideId::Error, {"错误", "錯誤", "Error", "エラー", "오류", "Ошибка"}},
    {UIStringWideId::Tips, {"提示", "提示", "Tips", "ヒント", "알림", "Подсказка"}},
    {UIStringWideId::ResolutionIsTooHigh, {"图像分辨率太大，将缩放到", "影像解析度太大，將縮放到", "Resolution is too high, it will be scaled down to", "解像度が大きすぎるため、縮小します: ", "이미지 해상도가 너무 커서 축소합니다: ", "Разрешение слишком велико, будет уменьшено до"}},
    {UIStringWideId::TheImageIsEmpty, {"图像为空，无法复制到剪贴板", "影像為空，無法複製到剪貼簿", "The image is empty and cannot be copied to the clipboard.", "画像が空のためクリップボードにコピーできません", "이미지가 비어 있어 클립보드에 복사할 수 없습니다", "Изображение пустое, невозможно скопировать в буфер обмена"}},
    {UIStringWideId::Channel, {"图像通道:  ", "影像通道:  ", "Channel:  ", "チャンネル:  ", "채널:  ", "Каналы:  "}},
    {UIStringWideId::UnsupportedImageFormats, {"不支持的图像格式", "不支援的圖像格式", "Unsupported image formats", "対応していない画像形式", "지원하지 않는 이미지 형식", "Неподдерживаемый формат изображения"}},
    {UIStringWideId::ImageFormatConversionFailed, {"图像格式转换失败", "圖像格式轉換失敗", "Image format conversion failed", "画像形式の変換に失敗しました", "이미지 형식 변환 실패", "Не удалось преобразовать формат изображения"}},
    {UIStringWideId::UnableToOpenClipboard, {"无法打开剪贴板", "無法開啟剪貼簿", "Unable to open clipboard", "クリップボードを開けません", "클립보드를 열 수 없습니다", "Не удалось открыть буфер обмена"}},
    {UIStringWideId::ClearingClipboardFailed, {"清空剪贴板失败", "清空剪貼簿失敗", "Clearing clipboard failed", "クリップボードの消去に失敗しました", "클립보드 비우기 실패", "Не удалось очистить буфер обмена"}},
    {UIStringWideId::SaveToImageFile, {"保存到图像文件", "儲存到圖像檔案", "Save to image file", "画像ファイルに保存", "이미지 파일로 저장", "Сохранить в файл изображения"}},
    {UIStringWideId::XX, {"XX", "XX", "XX", "XX", "XX", "XX"}},
    {UIStringWideId::CopyEXIFInfo, {"复制EXIF信息 (&E)", "複製 EXIF 資訊 (&E)", "Copy &EXIF info", "EXIF 情報をコピー (&E)", "EXIF 정보 복사 (&E)", "Копировать &EXIF"}},
    {UIStringWideId::CopyFilePath, {"复制文件路径 (&P)", "複製檔案路徑 (&P)", "Copy file &path", "ファイルパスをコピー (&P)", "파일 경로 복사 (&P)", "Копировать &путь"}},
    {UIStringWideId::CopyImageData, {"复制图像数据 (&C)", "複製影像資料 (&C)", "&Copy image data", "画像データをコピー (&C)", "이미지 데이터 복사 (&C)", "&Копировать данные изображения"}},
    {UIStringWideId::ShowEXIFInfo, {"显示EXIF信息 (&I)", "顯示 EXIF 資訊 (&I)", "Show EXIF &info", "EXIF 情報を表示 (&I)", "EXIF 정보 표시 (&I)", "Показать &EXIF"}},
    {UIStringWideId::OpenFileLocation, {"打开所在位置 (&L)", "開啟所在位置 (&L)", "Open file &location", "ファイルの場所を開く (&L)", "파일 위치 열기 (&L)", "Открыть &расположение файла"}},
    {UIStringWideId::MoveToRecycleBin, {"删除到回收站 (&D)", "刪除到資源回收筒 (&D)", "Move to recycle bin", "ごみ箱に移動 (&D)", "휴지통으로 이동 (&D)", "В &корзину"}},
    {UIStringWideId::Print1, {"打印 (&P)", "列印 (&P)", "&Print", "印刷 (&P)", "인쇄 (&P)", "&Печать"}},
    {UIStringWideId::Settings1, {"设置 (&S)", "設定 (&S)", "&Settings", "設定 (&S)", "설정 (&S)", "&Настройки"}},
    {UIStringWideId::About, {"关于 (&A)", "關於 (&A)", "&About", "このアプリについて (&A)", "정보 (&A)", "&О программе"}},
    {UIStringWideId::Exit, {"退出 (&X)", "結束 (&X)", "E&xit", "終了 (&X)", "종료 (&X)", "В&ыход"}},
    {UIStringWideId::OpenNewImage, {"打开新图像 (&O)", "開啟新圖像 (&O)", "&Open new image", "新しい画像を開く (&O)", "새 이미지 열기 (&O)", "&Открыть изображение"}},
    {UIStringWideId::FileProperties, {"文件属性 (&A)", "檔案屬性 (&A)", "File properties", "ファイルのプロパティ", "파일 속성", "Свойства файла"}},
    {UIStringWideId::Help, {"帮助 (&H)", "說明 (&H)", "&Help", "ヘルプ (&H)", "도움말 (&H)", "&Справка"}},
    {UIStringWideId::Fullscreen, {"全屏 (&F)", "全螢幕 (&F)", "&FullScreen", "全画面 (&F)", "전체 화면 (&F)", "Во весь &экран"}},
    {UIStringWideId::Settings2, {"设置", "設定", "Settings", "設定", "설정", "Настройки"}},
    {UIStringWideId::Print2, {"打印", "列印", "Print", "印刷", "인쇄", "Печать"}},
    {UIStringWideId::AssociationCompletedButThumbnail, {"文件关联已完成，但缩略图扩展注册失败。部分格式可能无法在资源管理器中显示 JarkViewer 缩略图。",
     "檔案關聯已完成，但縮圖擴充功能註冊失敗。部分格式可能無法在檔案總管中顯示 JarkViewer 縮圖。",
     "Association completed, but thumbnail extension registration failed. Some formats may not show JarkViewer thumbnails in File Explorer.",
     "関連付けは完了しましたが、サムネイル拡張の登録に失敗しました。一部の形式ではエクスプローラーのサムネイルが表示されない可能性があります。",
     "파일 연결은 완료되었지만 썸네일 확장 등록에 실패했습니다. 일부 형식은 탐색기에서 JarkViewer 썸네일이 표시되지 않을 수 있습니다.", "Ассоциации настроены, но не удалось зарегистрировать расширение миниатюр. Некоторые форматы могут не отображать миниатюры JarkViewer в Проводнике."}},
    {UIStringWideId::Batch, {"批量处理", "批次處理", "Batch", "バッチ処理", "일괄 처리", "Пакетная обработка"}},
    {UIStringWideId::MoveTheSelectedFiles, {"确定要把选中的 {} 个文件移到回收站吗？", "確定要將選取的 {} 個檔案移至資源回收筒嗎？", "Move the selected {} files to the recycle bin?", "選択した {} 個のファイルをごみ箱に移動しますか？", "선택한 {}개 파일을 휴지통으로 이동할까요?", "Переместить выбранные файлы ({}) в корзину?"}},
    {UIStringWideId::BatchProcess, {"批量处理 (&B)", "批次處理 (&B)", "&Batch process", "バッチ処理 (&B)", "일괄 처리 (&B)", "&Пакетная обработка"}},
    {UIStringWideId::ImageEditor, {"图像编辑与标注", "圖像編輯與標註", "Image editor", "画像編集・注釈", "이미지 편집·주석", "Редактор изображений"}},
    {UIStringWideId::OverwriteTheOriginalFile, {"确定要覆盖原文件吗？此操作不可撤销。", "確定要覆蓋原檔案嗎？此操作無法復原。",
     "Overwrite the original file? This cannot be undone.",
     "元のファイルを上書きしますか？この操作は取り消せません。",
     "원본 파일을 덮어쓸까요? 이 작업은 되돌릴 수 없습니다.", "Перезаписать исходный файл? Это действие необратимо."}},
    {UIStringWideId::EditAndAnnotate, {"编辑与标注 (&E)", "編輯與標註 (&E)", "&Edit and annotate", "編集と注釈 (&E)", "편집 및 주석 (&E)", "&Редактор и аннотации"}},
    {UIStringWideId::Slideshow, {"幻灯片播放 (&S)", "幻燈片播放 (&S)", "&Slideshow", "スライドショー (&S)", "슬라이드쇼 (&S)", "Слайд-шоу (&S)"}},
    {UIStringWideId::NoImagesToBatch, {"当前目录下没有可批量处理的图片", "目前資料夾沒有可批次處理的圖片", "No images to batch process in this folder", "このフォルダにバッチ処理できる画像がありません", "이 폴더에 일괄 처리할 이미지가 없습니다", "В этой папке нет изображений для пакетной обработки"}},
    {UIStringWideId::Rename, {"重命名 (&R)", "重新命名 (&R)", "&Rename", "名前を変更 (&R)", "이름 바꾸기 (&R)", "&Переименовать"}},
    {UIStringWideId::RenameFailedErrorCode, {"重命名失败，错误码", "重新命名失敗，錯誤碼", "Rename failed, error code", "名前の変更に失敗しました。エラーコード", "이름 바꾸기 실패, 오류 코드", "Не удалось переименовать, код ошибки"}},
    {UIStringWideId::CopyToTargetFolder, {"复制到目标文件夹 (&T)", "複製到目標資料夾 (&T)", "Copy &to target folder", "保存先フォルダーにコピー (&T)", "대상 폴더로 복사 (&T)", "&Копировать в папку назначения"}},
    {UIStringWideId::MoveToTargetFolder, {"移动到目标文件夹 (&M)", "移動到目標資料夾 (&M)", "&Move to target folder", "保存先フォルダーに移動 (&M)", "대상 폴더로 이동 (&M)", "&Переместить в папку назначения"}},
    {UIStringWideId::ChooseTargetFolder, {"选择目标文件夹…", "選擇目標資料夾…", "Choose target folder…", "保存先フォルダーを選択…", "대상 폴더 선택…", "Выбрать папку назначения…"}}, // （无加速键，&C 与「复制图像数据」冲突）
    {UIStringWideId::CopyFailedErrorCode, {"复制失败，错误码", "複製失敗，錯誤碼", "Copy failed, error code", "コピーに失敗しました。エラーコード", "복사 실패, 오류 코드", "Не удалось скопировать, код ошибки"}},
    {UIStringWideId::MoveFailedErrorCode, {"移动失败，错误码", "移動失敗，錯誤碼", "Move failed, error code", "移動に失敗しました。エラーコード", "이동 실패, 오류 코드", "Не удалось переместить, код ошибки"}},
    {UIStringWideId::OpenWithExternalEditor, {"用外部编辑器打开 (&W)", "用外部編輯器開啟 (&W)", "Open with external editor (&W)", "外部エディターで開く (&W)", "외부 편집기로 열기 (&W)", "Открыть во внешнем редакторе (&W)"}},
    {UIStringWideId::ChooseExternalEditor, {"选择外部编辑器…", "選擇外部編輯器…", "Choose external editor…", "外部エディターを選択…", "외부 편집기 선택…", "Выбрать внешний редактор…"}},
    {UIStringWideId::FailedToLaunchExternal, {"外部编辑器启动失败，代码", "外部編輯器啟動失敗，代碼", "Failed to launch external editor, code", "外部エディターの起動に失敗しました。コード", "외부 편집기 실행 실패, 코드", "Не удалось запустить внешний редактор, код"}},
    {UIStringWideId::ExportVideo, {"导出视频 (&V)", "匯出影片 (&V)", "&Export video", "動画を書き出す (&V)", "동영상 내보내기 (&V)", "&Экспорт видео"}}, // （右键菜单；当前图片没有视频时置灰）
    {UIStringWideId::FailedToExportVideo, {"导出视频失败，错误码", "匯出影片失敗，錯誤碼", "Failed to export video, error code", "動画の書き出しに失敗しました。エラーコード", "동영상 내보내기 실패, 오류 코드", "Не удалось экспортировать видео, код ошибки"}},
    {UIStringWideId::SetAsBackground, {"设置为背景", "設為背景", "Set as background", "背景に設定", "배경으로 설정", "Установить как фон"}},
    {UIStringWideId::DesktopWallpaper, {"桌面壁纸", "桌面桌布", "Desktop wallpaper", "デスクトップの壁紙", "바탕 화면 배경", "Обои рабочего стола"}},
    {UIStringWideId::LockScreenBackground, {"锁屏背景", "鎖定畫面背景", "Lock screen background", "ロック画面の背景", "잠금 화면 배경", "Фон экрана блокировки"}},
    {UIStringWideId::FailedToSetBackground, {"设置背景失败", "設定背景失敗", "Failed to set background", "背景を設定できませんでした", "배경 설정 실패", "Не удалось установить фон"}},
    {UIStringWideId::CheckThatTheImage, {"请检查图片是否可读取，以及 Windows 个性化设置是否受系统或组织策略限制。",
     "請檢查圖片是否可讀取，以及 Windows 個人化設定是否受系統或組織原則限制。",
     "Check that the image is readable and that Windows personalization is allowed by your system or organization policy.",
     "画像を読み取れることと、Windows の個人用設定がシステムや組織のポリシーで制限されていないことを確認してください。",
     "이미지를 읽을 수 있는지, Windows 개인 설정이 시스템 또는 조직 정책으로 제한되는지 확인하세요.",
     "Убедитесь, что изображение доступно и персонализация Windows не ограничена системными правилами или политикой организации."}},
};
static_assert(hasEveryIdOnce(UIStringWideEntries, static_cast<size_t>(UIStringWideId::Count)),
              "UIStringWideId IDs must be unique and complete");
constexpr auto UIStringTableWide = makeLookup(UIStringWideEntries);
} // namespace

namespace {

    // 当前语言对应的列；越界回落到简体中文
    size_t languageColumn() noexcept {
        const size_t column = static_cast<size_t>(jark::currentLanguage());
        return column < jark::kLanguageCount ? column : jark::kSimplifiedChineseIndex;
    }

    // 取某一列的文案，为空时依次回退到英文、简体中文
    std::string_view pick(const LocalizedRow& row, size_t column) noexcept {
        if (!row[column].empty())
            return row[column];
        if (!row[jark::kEnglishIndex].empty())
            return row[jark::kEnglishIndex];
        return row[jark::kSimplifiedChineseIndex];
    }

} // namespace

// 获取字符串
const char* const getUIString(const uint32_t stringidx) {
    if (stringidx >= STRING_MAX_NUM)
        return "NULL";

    const auto text = pick(UIStringTable[stringidx], languageColumn());
    return text.empty() ? "" : text.data();
}

// 宽字符版本由 UTF-8 文案转换而来，按值返回（见 stringRes.h：共用缓冲会互相覆盖）
UIStringWide getUIStringW(const uint32_t stringidx) {
    if (stringidx >= STRING_MAX_NUM)
        return UIStringWide(L"NULL");

    return UIStringWide(jarkUtils::utf8ToWstring(pick(UIStringTableWide[stringidx], languageColumn())));
}
