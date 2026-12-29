#pragma once

#include "AppStrings.h"
#include <string_view>

namespace AppStrings {

Language ActiveLanguage();

inline bool IsZhCN() {
    return ActiveLanguage() == Language::ChineseSimplified;
}

inline const wchar_t* ZhCN(const wchar_t* fallback, const wchar_t* chinese) {
    return IsZhCN() ? chinese : fallback;
}

// Keep persistent field IDs, comparison keys and decoder metadata language-neutral.
inline std::wstring_view InfoLabel(std::wstring_view key) {
    if (!IsZhCN()) return key;
    if (key == L"Zoom") return L"缩放";
    if (key == L"Progress") return L"进度";
    if (key == L"Histogram") return L"直方图";
    if (key == L"Position") return L"序号";
    if (key == L"File") return L"文件名";
    if (key == L"Pair") return L"配对";
    if (key == L"Rating") return L"评分";
    if (key == L"Size") return L"尺寸";
    if (key == L"Size & Zoom") return L"尺寸与缩放";
    if (key == L"Disk") return L"文件大小";
    if (key == L"Date") return L"日期";
    if (key == L"Format") return L"格式";
    if (key == L"Sharp") return L"清晰度";
    if (key == L"Ent") return L"信息熵";
    if (key == L"BPP") return L"每像素位数";
    if (key == L"Camera") return L"相机";
    if (key == L"Exp") return L"曝光";
    if (key == L"Lens") return L"镜头";
    if (key == L"Focal") return L"焦距";
    if (key == L"Profile") return L"色彩空间";
    if (key == L"Flash") return L"闪光灯";
    if (key == L"W.Bal") return L"白平衡";
    if (key == L"Meter") return L"测光模式";
    if (key == L"Prog") return L"曝光程序";
    if (key == L"Program") return L"软件";
    if (key == L"HDR Pro") return L"HDR 详情";
    if (key == L"D.Range") return L"动态范围";
    if (key == L"BitDepth") return L"位深";
    if (key == L"Transfer") return L"传递函数";
    if (key == L"Gamut") return L"色域";
    if (key == L"Mastering") return L"母版亮度";
    if (key == L"Pipeline") return L"渲染路径";
    if (key == L"ImagePeak") return L"图像峰值";
    if (key == L"Display") return L"显示器";
    if (key == L"Base") return L"基础层";
    if (key == L"GainMap") return L"增益图";
    if (key == L"GainRatio") return L"增益比";
    if (key == L"Blend") return L"混合权重";
    return key;
}

inline std::wstring_view InfoValue(std::wstring_view key) {
    if (!IsZhCN()) return key;
    if (key == L"Flash: On") return L"闪光灯开启";
    if (key == L"Flash: Off") return L"闪光灯关闭";
    if (key == L"Auto") return L"自动";
    if (key == L"Manual") return L"手动";
    if (key == L"Average") return L"平均测光";
    if (key == L"Center Weighted") return L"中央重点测光";
    if (key == L"Spot") return L"点测光";
    if (key == L"MultiSpot") return L"多点测光";
    if (key == L"Pattern") return L"多区测光";
    if (key == L"Partial") return L"局部测光";
    if (key == L"Other") return L"其他";
    if (key == L"Normal") return L"标准程序";
    if (key == L"Aperture Priority") return L"光圈优先";
    if (key == L"Shutter Priority") return L"快门优先";
    if (key == L"Creative") return L"创意模式";
    if (key == L"Action") return L"运动模式";
    if (key == L"Portrait") return L"人像模式";
    if (key == L"Landscape") return L"风景模式";
    if (key == L"Unknown") return L"未知";
    if (key == L"Embedded Profile") return L"嵌入的配置文件";
    if (key == L"Uncalibrated") return L"未校准";
    if (key == L"Linear") return L"线性";
    return key;
}

inline std::wstring_view FormatToken(std::wstring_view key) {
    if (key == L"sizes") return L"种尺寸";
    if (key == L"Uncompressed") return L"未压缩";
    if (key == L"Grayscale") return L"灰度";
    if (key == L"Palette") return L"调色板";
    if (key == L"Embedded") return L"内嵌";
    if (key == L"Bitmap") return L"位图";
    if (key == L"Region") return L"区域";
    if (key == L"Resized") return L"已调整尺寸";
    if (key == L"Callback") return L"回调";
    if (key == L"Pad") return L"填充";
    if (key == L"Progressive") return L"渐进式";
    if (key == L"Animated") return L"动画";
    if (key == L"Indexed") return L"索引色";
    if (key == L"Interlaced") return L"交错";
    if (key == L"Interlace") return L"交错";
    if (key == L"Baseline") return L"基线";
    if (key == L"Lossless") return L"无损";
    if (key == L"Lossy") return L"有损";
    if (key == L"Alpha") return L"透明通道";
    if (key == L"Anim") return L"动画";
    if (key == L"Prog") return L"渐进式";
    if (key == L"Scaled") return L"已缩放";
    if (key == L"GainMap") return L"增益图";
    if (key == L"Float") return L"浮点";
    if (key == L"Preview") return L"预览";
    if (key == L"Full") return L"全精度";
    if (key == L"Half") return L"半精度";
    if (key == L"Linear") return L"线性";
    if (key == L"Seq") return L"序列";
    if (key == L"Source") return L"源";
    if (key == L"Target") return L"目标";
    if (key == L"Native") return L"原生";
    if (key == L"Transform") return L"变换";
    if (key == L"Scaler") return L"缩放";
    if (key == L"Raw") return L"原始";
    if (key == L"Unknown") return L"未知";
    return key;
}

// Only use on generated format descriptions, never paths or user metadata.
inline std::wstring FormatDescription(std::wstring_view text) {
    if (!IsZhCN()) return std::wstring(text);
    std::wstring result;
    while (!text.empty()) {
        const auto end = text.find_first_not_of(L"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789");
        if (end == 0) {
            if (text.starts_with(L"-bit") && !result.empty() && result.back() >= L'0' && result.back() <= L'9') {
                result += L" 位";
                text.remove_prefix(4);
            } else {
                result += text.front();
                text.remove_prefix(1);
            }
        } else {
            const auto word = text.substr(0, end);
            result += FormatToken(word);
            text.remove_prefix(word.size());
        }
    }
    return result;
}

inline const wchar_t* ExportError(const wchar_t* message) {
    if (!IsZhCN()) return message;
    const std::wstring_view text(message);
    if (text == L"Failed to create image pipeline.") return L"无法创建图像处理管线。";
    if (text == L"Failed to create output stream.") return L"无法创建输出流。";
    if (text == L"Failed to open output file.") return L"无法打开输出文件。";
    if (text == L"Failed to create encoder.") return L"无法创建编码器。";
    if (text == L"Failed to initialize encoder.") return L"无法初始化编码器。";
    if (text == L"Failed to create encoder frame.") return L"无法创建编码帧。";
    if (text == L"Failed to initialize frame encode.") return L"无法初始化帧编码。";
    if (text == L"Failed to write image data.") return L"无法写入图像数据。";
    if (text == L"Failed to commit frame.") return L"无法提交图像帧。";
    if (text == L"Failed to commit encoder.") return L"无法提交编码结果。";
    if (text == L"Failed to overwrite target file.") return L"无法覆盖目标文件。";
    if (text == L"Invalid clipboard snapshot.") return L"剪贴板快照无效。";
    if (text == L"Failed to open clipboard.") return L"无法打开剪贴板。";
    return message;
}

inline std::wstring ExportFormat(const std::wstring& name) {
    if (!IsZhCN()) return name;
    const auto pos = name.find(L" Image (*");
    if (pos == std::wstring::npos) return name;
    return name.substr(0, pos) + L" 图像" + name.substr(pos + 6);
}

// Download callbacks run on worker threads. Resolve the language on the UI thread.
inline std::wstring DownloadStatus(const std::wstring& status) {
    if (!IsZhCN()) return status;
    if (status.starts_with(L"\u2717 ")) return L"\u2717 " + DownloadStatus(status.substr(2));
    if (status == L"Update Failed") return L"更新失败";
    if (status == L"Failed (Retry)") return L"失败（重试）";
    if (status == L"Download Complete") return L"下载完成";
    if (status == L"Download Failed (Retry)") return L"下载失败（重试）";
    if (status.starts_with(L"Connecting (")) return L"连接中 " + status.substr(11);
    if (status.starts_with(L"Updating (")) return L"更新中 " + status.substr(9);
    if (status.starts_with(L"Downloading (")) return L"下载中 " + status.substr(12);
    return status;
}

// Translate built-in names only. Custom names and prompt templates are user data.
inline std::wstring ActionLabel(std::string_view id, const std::wstring& name) {
    if (!IsZhCN()) return name;
    if (id == "action_ai_enhance" && name == L"AI Detail Enhancement & Texture Refine") return L"AI 画质精修与细节增强";
    if (id == "action_inpaint_watermark" && name == L"Smart Inpaint & Object Removal") return L"智能修补与物体移除";
    if (id == "action_studio_lighting" && name == L"Studio Lighting & Commercial Render") return L"影棚布光与商业渲染";
    if (id == "action_sketch_to_photo" && name == L"Sketch & Concept to Photorealism") return L"设计线稿与草图写实渲染";
    if (id == "action_anime_style" && name == L"Anime & Illustration Stylization") return L"动漫与插画风格化";
    return name;
}

} // namespace AppStrings
