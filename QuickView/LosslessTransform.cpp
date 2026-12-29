#include "pch.h"
#include "LocalizedText.h"
#include "LosslessTransform.h"
#include "EditState.h"
#include "StringUtils.h"

#include <memory>
// Include libjpeg-turbo header
#include <turbojpeg.h>


// JPEG magic bytes: FF D8 FF
static const unsigned char JPEG_MAGIC[] = { 0xFF, 0xD8, 0xFF };
// PNG magic bytes: 89 50 4E 47
static const unsigned char PNG_MAGIC[] = { 0x89, 0x50, 0x4E, 0x47 };

// Helper: Read file into memory
static std::unique_ptr<unsigned char[]> ReadFileToMemory(LPCWSTR filePath, unsigned int& lengthBytes) {
    const unsigned int MAX_FILE_SIZE = 1024 * 1024 * 100; // 100 MB
    
    lengthBytes = 0;
    HANDLE hFile = ::CreateFileW(filePath, GENERIC_READ, FILE_SHARE_READ, 
                                  NULL, OPEN_EXISTING, 0, NULL);
    if (hFile == INVALID_HANDLE_VALUE) {
        return nullptr;
    }
    
    LARGE_INTEGER fileSize;
    if (!::GetFileSizeEx(hFile, &fileSize) || fileSize.QuadPart > MAX_FILE_SIZE) {
        ::CloseHandle(hFile);
        return nullptr;
    }
    
    std::unique_ptr<unsigned char[]> buffer(new(std::nothrow) unsigned char[static_cast<size_t>(fileSize.QuadPart)]);
    if (!buffer) {
        ::CloseHandle(hFile);
        return nullptr;
    }
    
    DWORD bytesRead;
    if (!::ReadFile(hFile, buffer.get(), static_cast<DWORD>(fileSize.QuadPart), &bytesRead, NULL) ||
        bytesRead != fileSize.QuadPart) {
        ::CloseHandle(hFile);
        return nullptr;
    }
    
    ::CloseHandle(hFile);
    lengthBytes = static_cast<unsigned int>(fileSize.QuadPart);
    return buffer;
}

// Helper: Read first N bytes of file to check magic
static bool ReadFileMagic(LPCWSTR filePath, unsigned char* buffer, size_t count) {
    HANDLE hFile = ::CreateFileW(filePath, GENERIC_READ, FILE_SHARE_READ,
                                  NULL, OPEN_EXISTING, 0, NULL);
    if (hFile == INVALID_HANDLE_VALUE) {
        return false;
    }
    
    DWORD bytesRead;
    bool ok = ::ReadFile(hFile, buffer, static_cast<DWORD>(count), &bytesRead, NULL) &&
              bytesRead == count;
    
    ::CloseHandle(hFile);
    return ok;
}

// Helper: Write memory to file (with safe temp file approach)
static bool WriteMemoryToFile(LPCWSTR filePath, unsigned char* buffer, unsigned int lengthBytes,
                               std::wstring& errorDetail) {
    errorDetail.clear();
    
    // Get ALL original file times (create, access, modify)
    FILETIME ftCreate, ftAccess, ftModify;
    bool restoreTime = false;
    HANDLE hExisting = ::CreateFileW(filePath, GENERIC_READ, FILE_SHARE_READ,
                                      NULL, OPEN_EXISTING, 0, NULL);
    if (hExisting != INVALID_HANDLE_VALUE) {
        restoreTime = ::GetFileTime(hExisting, &ftCreate, &ftAccess, &ftModify) != 0;
        ::CloseHandle(hExisting);
    }
    
    // Write to temp file first for safety
    std::wstring tempPath = std::wstring(filePath) + L".tmp";
    HANDLE hFile = ::CreateFileW(tempPath.c_str(), GENERIC_WRITE, 0,
                                  NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hFile == INVALID_HANDLE_VALUE) {
        DWORD err = GetLastError();
        errorDetail = AppStrings::ZhCN(L"Cannot create temp file (error ", L"无法创建临时文件 (错误代码 ") + std::to_wstring(err) + L")";
        return false;
    }
    
    DWORD bytesWritten;
    bool ok = ::WriteFile(hFile, buffer, lengthBytes, &bytesWritten, NULL) &&
              bytesWritten == lengthBytes;
    
    // Restore ALL original timestamps (create, access, modify)
    if (ok && restoreTime) {
        ::SetFileTime(hFile, &ftCreate, &ftAccess, &ftModify);
    }
    
    ::CloseHandle(hFile);
    
    if (!ok) {
        ::DeleteFileW(tempPath.c_str());
        errorDetail = AppStrings::ZhCN(L"Failed to write temp file", L"无法写入临时文件");
        return false;
    }
    
    // Replace original with temp using MoveFileEx with REPLACE_EXISTING
    // This is atomic on NTFS and handles file locking better
    if (!::MoveFileExW(tempPath.c_str(), filePath, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DWORD err = GetLastError();
        
        // Try alternative: delete original first then move
        if (::DeleteFileW(filePath)) {
            if (::MoveFileW(tempPath.c_str(), filePath)) {
                return true;  // Success via fallback path
            }
        }
        
        // Failed - clean up temp file
        ::DeleteFileW(tempPath.c_str());
        
        switch (err) {
            case ERROR_ACCESS_DENIED:
                errorDetail = AppStrings::ZhCN(L"Access denied - file may be in use or read-only", L"拒绝访问，文件可能正在使用或为只读");
                break;
            case ERROR_SHARING_VIOLATION:
                errorDetail = AppStrings::ZhCN(L"File is locked by another process", L"文件已被其他进程锁定");
                break;
            default:
                errorDetail = AppStrings::ZhCN(L"Cannot replace file (error ", L"无法替换文件 (错误代码 ") + std::to_wstring(err) + L")";
                break;
        }
        return false;
    }
    
    return true;
}

// Helper: Convert TransformType to TurboJPEG operation code
static int TransformTypeToTJOp(TransformType type) {
    switch (type) {
        case TransformType::Rotate90CW:     return TJXOP_ROT90;
        case TransformType::Rotate90CCW:    return TJXOP_ROT270;
        case TransformType::Rotate180:      return TJXOP_ROT180;
        case TransformType::FlipHorizontal: return TJXOP_HFLIP;
        case TransformType::FlipVertical:   return TJXOP_VFLIP;
        default:                            return TJXOP_NONE;
    }
}

bool CLosslessTransform::IsJPEG(LPCWSTR filePath) {
    if (!filePath) return false;
    
    // Check file content magic bytes, not just extension
    unsigned char magic[4] = { 0 };
    if (!ReadFileMagic(filePath, magic, 4)) {
        return false;
    }
    
    // JPEG starts with FF D8 FF
    return (magic[0] == JPEG_MAGIC[0] && 
            magic[1] == JPEG_MAGIC[1] && 
            magic[2] == JPEG_MAGIC[2]);
}

bool CLosslessTransform::IsJPEGByExtension(LPCWSTR filePath) {
    if (!filePath) return false;
    
    std::wstring path(filePath);
    size_t dotPos = path.rfind(L'.');
    if (dotPos == std::wstring::npos) return false;
    
    std::wstring ext = path.substr(dotPos);
    // Convert to lowercase
    for (auto& c : ext) c = towlower(c);
    
    return (ext == L".jpg" || ext == L".jpeg" || ext == L".jpe");
}

TransformResult CLosslessTransform::TransformJPEG(
    LPCWSTR inputPath, 
    LPCWSTR outputPath, 
    TransformType type) {
    
    if (!inputPath || !outputPath) {
        return TransformResult::Error(AppStrings::ZhCN(L"Invalid file path", L"文件路径无效"));
    }
    
    // Read input file
    unsigned int inputSize;
    auto inputData = ReadFileToMemory(inputPath, inputSize);
    if (!inputData) {
        return TransformResult::Error(AppStrings::ZhCN(L"Failed to read file", L"无法读取文件"));
    }
    
    // Verify it's actually a JPEG by checking magic bytes
    if (inputSize < 3 || 
        inputData[0] != JPEG_MAGIC[0] || 
        inputData[1] != JPEG_MAGIC[1] || 
        inputData[2] != JPEG_MAGIC[2]) {
        
        // Check if it's a PNG masquerading as JPEG
        if (inputSize >= 4 && 
            inputData[0] == PNG_MAGIC[0] && 
            inputData[1] == PNG_MAGIC[1]) {
            return TransformResult::Error(AppStrings::ZhCN(L"File is PNG (not JPEG) - using generic transform", L"文件为 PNG，使用通用变换"));
        }
        
        return TransformResult::Error(AppStrings::ZhCN(L"Not a valid JPEG file", L"无效的 JPEG 文件"));
    }
    
    // Initialize TurboJPEG transformer with RAII
    auto tjDeleter = [](tjhandle h) { if (h) tj3Destroy(h); };
    std::unique_ptr<void, decltype(tjDeleter)> tjHandle(tj3Init(TJINIT_TRANSFORM), tjDeleter);
    if (!tjHandle) {
        return TransformResult::Error(AppStrings::ZhCN(L"Failed to initialize JPEG transformer", L"无法初始化 JPEG 变换器"));
    }
    
    // Set up transformation
    tjtransform transform = {};
    transform.op = TransformTypeToTJOp(type);
    
    // First try PERFECT transformation (lossless)
    transform.options = TJXOPT_PERFECT; 
    
    // Perform transformation
    unsigned char* outputDataRaw = nullptr;
    size_t outputSize = 0;
    
    EditQuality quality = EditQuality::Lossless;
    
    int result = tj3Transform(tjHandle.get(), inputData.get(), inputSize, 1, 
                               &outputDataRaw, &outputSize, &transform);
                               
    auto memDeleter = [](unsigned char* p) { if (p) tj3Free(p); };
    std::unique_ptr<unsigned char, decltype(memDeleter)> outputData(outputDataRaw, memDeleter);
    
    // If perfect transform failed due to MCU alignment, try TRIM
    if (result != 0) {
        const char* errStr = tj3GetErrorStr(tjHandle.get());
        // Check for "perfect" or "MCU" in error message
        // libjpeg-turbo usually says "Transform is not perfect"
        if (errStr && (strstr(errStr, "perfect") != nullptr || strstr(errStr, "MCU") != nullptr)) {
            // Retry with TRIM
            transform.options = TJXOPT_TRIM;
            
            outputData.reset(); // Release prior output, if any
            result = tj3Transform(tjHandle.get(), inputData.get(), inputSize, 1,
                                   &outputDataRaw, &outputSize, &transform);
            outputData.reset(outputDataRaw);
            
            if (result == 0) {
                quality = EditQuality::EdgeAdapted;
            }
        }
    }
    
    // explicitly clear input buffer, though it would automatically be destroyed on scope exit
    inputData.reset(); 
    
    TransformResult transformResult;
    
    if (result == 0 && outputData) {
        // Reset EXIF Orientation tag to 1 (Normal) after physical DCT transform
        ResetJpegExifOrientationTo1(outputData.get(), outputSize);

        // Write output file
        std::wstring writeError;
        if (WriteMemoryToFile(outputPath, outputData.get(), static_cast<unsigned int>(outputSize), writeError)) {
            transformResult = TransformResult::OK(quality);
        } else {
            transformResult = TransformResult::Error(writeError);
        }
    } else {
        std::wstring errMsg = AppStrings::ZhCN(L"JPEG transformation failed", L"JPEG 变换失败");
        const char* errStr = tj3GetErrorStr(tjHandle.get());
        if (errStr) {
            std::wstring wideErr = QuickView::Utf8ToWide(errStr);
            if (!wideErr.empty()) {
                errMsg += L": " + wideErr;
            }
        }
        transformResult = TransformResult::Error(errMsg);
    }
    
    return transformResult;
}

TransformResult CLosslessTransform::TransformJPEG(LPCWSTR inputPath, LPCWSTR outputPath, const Transform2D& netTransform) {
    if (!inputPath || !outputPath) {
        return TransformResult::Error(AppStrings::ZhCN(L"Invalid path parameters", L"路径参数无效"));
    }
    
    unsigned int inputSize = 0;
    std::unique_ptr<unsigned char[]> inputData = ReadFileToMemory(inputPath, inputSize);
    if (!inputData || inputSize == 0) {
        return TransformResult::Error(AppStrings::ZhCN(L"Failed to read file", L"无法读取文件"));
    }
    
    if (inputSize < 3 || inputData[0] != JPEG_MAGIC[0] || inputData[1] != JPEG_MAGIC[1] || inputData[2] != JPEG_MAGIC[2]) {
        return TransformResult::Error(AppStrings::ZhCN(L"Not a valid JPEG file", L"无效的 JPEG 文件"));
    }
    
    auto tjDeleter = [](tjhandle h) { if (h) tj3Destroy(h); };
    std::unique_ptr<void, decltype(tjDeleter)> tjHandle(tj3Init(TJINIT_TRANSFORM), tjDeleter);
    if (!tjHandle) {
        return TransformResult::Error(AppStrings::ZhCN(L"Failed to initialize JPEG transformer", L"无法初始化 JPEG 变换器"));
    }
    
    tjtransform transform = {};
    int rot = (netTransform.Rotation % 360 + 360) % 360;
    if (rot == 0) {
        transform.op = netTransform.FlipH ? TJXOP_HFLIP : TJXOP_NONE;
    } else if (rot == 90) {
        transform.op = netTransform.FlipH ? TJXOP_TRANSVERSE : TJXOP_ROT90;
    } else if (rot == 180) {
        transform.op = netTransform.FlipH ? TJXOP_VFLIP : TJXOP_ROT180;
    } else if (rot == 270) {
        transform.op = netTransform.FlipH ? TJXOP_TRANSPOSE : TJXOP_ROT270;
    }
    
    transform.options = TJXOPT_PERFECT; 
    
    unsigned char* outputDataRaw = nullptr;
    size_t outputSize = 0;
    EditQuality quality = EditQuality::Lossless;
    
    int result = tj3Transform(tjHandle.get(), inputData.get(), inputSize, 1, &outputDataRaw, &outputSize, &transform);
    auto memDeleter = [](unsigned char* p) { if (p) tj3Free(p); };
    std::unique_ptr<unsigned char, decltype(memDeleter)> outputData(outputDataRaw, memDeleter);
    
    if (result != 0) {
        transform.options = TJXOPT_TRIM;
        outputData.reset();
        result = tj3Transform(tjHandle.get(), inputData.get(), inputSize, 1, &outputDataRaw, &outputSize, &transform);
        outputData.reset(outputDataRaw);
        if (result == 0) {
            quality = EditQuality::EdgeAdapted;
        }
    }
    
    inputData.reset(); 
    
    TransformResult transformResult;
    if (result == 0 && outputData) {
        ResetJpegExifOrientationTo1(outputData.get(), outputSize);
        std::wstring writeError;
        if (WriteMemoryToFile(outputPath, outputData.get(), static_cast<unsigned int>(outputSize), writeError)) {
            transformResult = TransformResult::OK(quality);
        } else {
            transformResult = TransformResult::Error(writeError);
        }
    } else {
        std::wstring errMsg = AppStrings::ZhCN(L"Single-pass JPEG transformation failed", L"单次 JPEG 变换失败");
        const char* errStr = tj3GetErrorStr(tjHandle.get());
        if (errStr) {
            std::wstring wideErr = QuickView::Utf8ToWide(errStr);
            if (!wideErr.empty()) {
                errMsg += L": " + wideErr;
            }
        }
        transformResult = TransformResult::Error(errMsg);
    }
    
    return transformResult;
}

TransformResult CLosslessTransform::TransformGeneric(
    LPCWSTR inputPath, 
    LPCWSTR outputPath, 
    TransformType type) {
    
    // For non-JPEG files, use WIC to decode, transform, and re-encode
    // PNG/BMP/GIF are lossless formats - re-encoding preserves quality
    // JPEG/WebP lossy would lose quality
    
    HRESULT hr = S_OK;
    
    // Read original file times first
    FILETIME ftCreate, ftAccess, ftModify;
    bool restoreTime = false;
    HANDLE hTimeFile = ::CreateFileW(inputPath, GENERIC_READ, FILE_SHARE_READ,
                                      NULL, OPEN_EXISTING, 0, NULL);
    if (hTimeFile != INVALID_HANDLE_VALUE) {
        restoreTime = ::GetFileTime(hTimeFile, &ftCreate, &ftAccess, &ftModify) != 0;
        ::CloseHandle(hTimeFile);
    }
    
    ComPtr<IWICImagingFactory> wicFactory;
    hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                          IID_PPV_ARGS(&wicFactory));
    if (FAILED(hr)) {
        return TransformResult::Error(AppStrings::ZhCN(L"Failed to create WIC factory", L"无法创建 WIC 工厂"));
    }
    
    // Load image with cache on load to release file handle early
    ComPtr<IWICBitmapDecoder> decoder;
    hr = wicFactory->CreateDecoderFromFilename(inputPath, nullptr, GENERIC_READ,
                                                WICDecodeMetadataCacheOnLoad, &decoder);
    if (FAILED(hr)) {
        return TransformResult::Error(AppStrings::ZhCN(L"Failed to load image", L"无法加载图像"));
    }
    
    ComPtr<IWICBitmapFrameDecode> frame;
    hr = decoder->GetFrame(0, &frame);
    if (FAILED(hr)) {
        return TransformResult::Error(AppStrings::ZhCN(L"Failed to get image frame", L"无法获取图像帧"));
    }
    
    // Get original encoder CLSID before releasing decoder
    GUID containerFormat;
    hr = decoder->GetContainerFormat(&containerFormat);
    if (FAILED(hr)) {
        return TransformResult::Error(AppStrings::ZhCN(L"Failed to get image format", L"无法获取图像格式"));
    }
    
    // Determine format name for message
    bool isLosslessFormat = (containerFormat == GUID_ContainerFormatPng ||
                             containerFormat == GUID_ContainerFormatBmp ||
                             containerFormat == GUID_ContainerFormatGif ||
                             containerFormat == GUID_ContainerFormatTiff);
    
    // Cache the image in memory to release the file handle
    ComPtr<IWICBitmap> cachedBitmap;
    hr = wicFactory->CreateBitmapFromSource(frame.Get(), WICBitmapCacheOnLoad, &cachedBitmap);
    if (FAILED(hr)) {
        return TransformResult::Error(AppStrings::ZhCN(L"Failed to cache image in memory", L"无法在内存中缓存图像"));
    }
    
    // Release decoder and frame to free file handle
    frame.Reset();
    decoder.Reset();
    
    // Determine WIC rotation
    WICBitmapTransformOptions wicTransform;
    switch (type) {
        case TransformType::Rotate90CW:     wicTransform = WICBitmapTransformRotate90; break;
        case TransformType::Rotate90CCW:    wicTransform = WICBitmapTransformRotate270; break;
        case TransformType::Rotate180:      wicTransform = WICBitmapTransformRotate180; break;
        case TransformType::FlipHorizontal: wicTransform = WICBitmapTransformFlipHorizontal; break;
        case TransformType::FlipVertical:   wicTransform = WICBitmapTransformFlipVertical; break;
        default:                            wicTransform = WICBitmapTransformRotate0; break;
    }
    
    // Apply rotation using WIC FlipRotator on the cached bitmap
    ComPtr<IWICBitmapFlipRotator> rotator;
    hr = wicFactory->CreateBitmapFlipRotator(&rotator);
    if (FAILED(hr)) {
        return TransformResult::Error(AppStrings::ZhCN(L"Failed to create rotator", L"无法创建旋转器"));
    }
    
    hr = rotator->Initialize(cachedBitmap.Get(), wicTransform);
    if (FAILED(hr)) {
        return TransformResult::Error(AppStrings::ZhCN(L"Failed to apply rotation", L"无法旋转图像"));
    }
    
    // For in-place transform, we need to use a temp file
    std::wstring tempPath = std::wstring(outputPath) + L".wic.tmp";
    
    // Create encoder
    ComPtr<IWICBitmapEncoder> encoder;
    hr = wicFactory->CreateEncoder(containerFormat, nullptr, &encoder);
    if (FAILED(hr)) {
        // Fallback to PNG
        hr = wicFactory->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder);
        isLosslessFormat = true;  // PNG is lossless
        if (FAILED(hr)) {
            return TransformResult::Error(AppStrings::ZhCN(L"Failed to create encoder", L"无法创建编码器"));
        }
    }
    
    // Create output stream
    ComPtr<IWICStream> stream;
    hr = wicFactory->CreateStream(&stream);
    if (FAILED(hr)) {
        return TransformResult::Error(AppStrings::ZhCN(L"Failed to create output stream", L"无法创建输出流"));
    }
    
    hr = stream->InitializeFromFilename(tempPath.c_str(), GENERIC_WRITE);
    if (FAILED(hr)) {
        return TransformResult::Error(AppStrings::ZhCN(L"Failed to open output file", L"无法打开输出文件"));
    }
    
    hr = encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache);
    if (FAILED(hr)) {
        return TransformResult::Error(AppStrings::ZhCN(L"Failed to initialize encoder", L"无法初始化编码器"));
    }
    
    // Create frame
    ComPtr<IWICBitmapFrameEncode> frameEncode;
    hr = encoder->CreateNewFrame(&frameEncode, nullptr);
    if (FAILED(hr)) {
        return TransformResult::Error(AppStrings::ZhCN(L"Failed to create output frame", L"无法创建输出帧"));
    }
    
    hr = frameEncode->Initialize(nullptr);
    if (FAILED(hr)) {
        return TransformResult::Error(AppStrings::ZhCN(L"Failed to initialize output frame", L"无法初始化输出帧"));
    }
    
    // Write rotated image
    UINT width, height;
    rotator->GetSize(&width, &height);
    hr = frameEncode->SetSize(width, height);
    if (FAILED(hr)) {
        return TransformResult::Error(AppStrings::ZhCN(L"Failed to set output size", L"无法设置输出尺寸"));
    }
    
    // Get pixel format
    WICPixelFormatGUID pixelFormat;
    rotator->GetPixelFormat(&pixelFormat);
    hr = frameEncode->SetPixelFormat(&pixelFormat);
    
    hr = frameEncode->WriteSource(rotator.Get(), nullptr);
    if (FAILED(hr)) {
        ::DeleteFileW(tempPath.c_str());
        return TransformResult::Error(AppStrings::ZhCN(L"Failed to write output image", L"无法写入输出图像"));
    }
    
    hr = frameEncode->Commit();
    if (FAILED(hr)) {
        ::DeleteFileW(tempPath.c_str());
        return TransformResult::Error(AppStrings::ZhCN(L"Failed to commit output frame", L"无法提交输出帧"));
    }
    
    hr = encoder->Commit();
    if (FAILED(hr)) {
        ::DeleteFileW(tempPath.c_str());
        return TransformResult::Error(AppStrings::ZhCN(L"Failed to commit output file", L"无法提交输出文件"));
    }
    
    // Close the stream before moving
    stream.Reset();
    encoder.Reset();
    frameEncode.Reset();
    
    // Restore original timestamps on temp file before move
    if (restoreTime) {
        HANDLE hOutFile = ::CreateFileW(tempPath.c_str(), FILE_WRITE_ATTRIBUTES, 0,
                                         NULL, OPEN_EXISTING, 0, NULL);
        if (hOutFile != INVALID_HANDLE_VALUE) {
            ::SetFileTime(hOutFile, &ftCreate, &ftAccess, &ftModify);
            ::CloseHandle(hOutFile);
        }
    }
    
    // Move temp file to output
    if (!::MoveFileExW(tempPath.c_str(), outputPath, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DWORD err = GetLastError();
        ::DeleteFileW(tempPath.c_str());
        return TransformResult::Error(AppStrings::ZhCN(L"Failed to save file (error ", L"无法保存文件 (错误代码 ") + std::to_wstring(err) + L")");
    }
    
    // Return appropriate quality based on format
    if (isLosslessFormat) {
        return TransformResult::OK(EditQuality::LosslessReenc);
    } else {
        return TransformResult::OK(EditQuality::Lossy);
    }
}

const wchar_t* CLosslessTransform::GetTransformName(TransformType type) {
    switch (type) {
        case TransformType::Rotate90CW:     return AppStrings::ZhCN(L"Rotate 90\x00B0 CW", L"顺时针旋转 90°");
        case TransformType::Rotate90CCW:    return AppStrings::ZhCN(L"Rotate 90\x00B0 CCW", L"逆时针旋转 90°");
        case TransformType::Rotate180:      return AppStrings::ZhCN(L"Rotate 180\x00B0", L"旋转 180°");
        case TransformType::FlipHorizontal: return AppStrings::ZhCN(L"Flip Horizontal", L"水平翻转");
        case TransformType::FlipVertical:   return AppStrings::ZhCN(L"Flip Vertical", L"垂直翻转");
        default:                            return AppStrings::ZhCN(L"Unknown", L"未知");
    }
}

bool CLosslessTransform::ResetJpegExifOrientationTo1(unsigned char* data, size_t lengthBytes) {
    if (!data || lengthBytes < 14) return false;

    // Check SOI (FF D8)
    if (data[0] != 0xFF || data[1] != 0xD8) return false;

    size_t pos = 2;
    while (pos + 4 < lengthBytes) {
        if (data[pos] != 0xFF) {
            pos++;
            continue;
        }

        uint8_t marker = data[pos + 1];
        if (marker == 0xDA || marker == 0xD9) {
            // Start of Scan or End of Image
            break;
        }

        uint16_t segmentLen = (static_cast<uint16_t>(data[pos + 2]) << 8) | data[pos + 3];
        if (segmentLen < 2 || pos + 2 + segmentLen > lengthBytes) break;

        if (marker == 0xE1 && segmentLen >= 14) { // APP1 Marker
            size_t payloadPos = pos + 4;
            // Check "Exif\0\0"
            if (data[payloadPos] == 'E' && data[payloadPos + 1] == 'x' &&
                data[payloadPos + 2] == 'i' && data[payloadPos + 3] == 'f' &&
                data[payloadPos + 4] == 0 && data[payloadPos + 5] == 0) {

                size_t tiffStart = payloadPos + 6;
                if (tiffStart + 8 > pos + 2 + segmentLen) break;

                bool isLittleEndian = false;
                if (data[tiffStart] == 'I' && data[tiffStart + 1] == 'I') {
                    isLittleEndian = true;
                } else if (data[tiffStart] == 'M' && data[tiffStart + 1] == 'M') {
                    isLittleEndian = false;
                } else {
                    break;
                }

                auto read16 = [isLittleEndian](const uint8_t* p) -> uint16_t {
                    return isLittleEndian ? (p[0] | (static_cast<uint16_t>(p[1]) << 8))
                                          : ((static_cast<uint16_t>(p[0]) << 8) | p[1]);
                };
                auto read32 = [isLittleEndian](const uint8_t* p) -> uint32_t {
                    return isLittleEndian ? (p[0] | (static_cast<uint32_t>(p[1]) << 8) |
                                             (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24))
                                          : ((static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) |
                                             (static_cast<uint32_t>(p[2]) << 8) | p[3]);
                };

                uint16_t alignCheck = read16(&data[tiffStart + 2]);
                if (alignCheck != 0x002A) break; // 42

                uint32_t ifd0Offset = read32(&data[tiffStart + 4]);
                size_t ifdPos = tiffStart + ifd0Offset;

                if (ifdPos + 2 > pos + 2 + segmentLen) break;
                uint16_t numEntries = read16(&data[ifdPos]);
                size_t entryPos = ifdPos + 2;

                for (uint16_t i = 0; i < numEntries; i++) {
                    if (entryPos + 12 > pos + 2 + segmentLen) break;

                    uint16_t tag = read16(&data[entryPos]);
                    if (tag == 0x0112) { // Orientation Tag
                        // Type 3 = SHORT, Count = 1
                        // Write 1 (Normal) in appropriate byte order
                        if (isLittleEndian) {
                            data[entryPos + 8] = 1;
                            data[entryPos + 9] = 0;
                        } else {
                            data[entryPos + 8] = 0;
                            data[entryPos + 9] = 1;
                        }
                        return true;
                    }
                    entryPos += 12;
                }
            }
        }

        pos += 2 + segmentLen;
    }
    return false;
}

