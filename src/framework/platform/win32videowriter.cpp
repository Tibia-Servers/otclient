#ifdef _WIN32

#include "win32videowriter.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shellapi.h>
#include <shlobj.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <codecapi.h>
#include <wrl/client.h>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <format>
#include <fstream>

#pragma comment(lib, "mfuuid.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "shell32.lib")

using Microsoft::WRL::ComPtr;
namespace fs = std::filesystem;

namespace {
    constexpr int MAX_FRAMES = 8;

    struct MediaFoundation
    {
        decltype(&::MFStartup) startup{};
        decltype(&::MFShutdown) shutdown{};
        decltype(&::MFCreateAttributes) createAttributes{};
        decltype(&::MFCreateMediaType) createMediaType{};
        decltype(&::MFCreateSample) createSample{};
        decltype(&::MFCreateMemoryBuffer) createMemoryBuffer{};
        decltype(&::MFCreateSinkWriterFromURL) createSinkWriter{};

        bool load()
        {
            const HMODULE plat = LoadLibraryExW(L"mfplat.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
            const HMODULE rw = LoadLibraryExW(L"mfreadwrite.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
            if (!plat || !rw)
                return false;
            const auto get = [](HMODULE lib, const char* name, auto& fn) {
                fn = reinterpret_cast<std::remove_reference_t<decltype(fn)>>(reinterpret_cast<void*>(GetProcAddress(lib, name)));
                return fn != nullptr;
            };
            return get(plat, "MFStartup", startup) && get(plat, "MFShutdown", shutdown) && get(plat, "MFCreateAttributes", createAttributes) &&
                get(plat, "MFCreateMediaType", createMediaType) && get(plat, "MFCreateSample", createSample) &&
                get(plat, "MFCreateMemoryBuffer", createMemoryBuffer) && get(rw, "MFCreateSinkWriterFromURL", createSinkWriter);
        }
    };

    HRESULT setCommon(IMFMediaType* type, const GUID& format, const int width, const int height)
    {
        HRESULT hr = type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        if (SUCCEEDED(hr)) hr = type->SetGUID(MF_MT_SUBTYPE, format);
        if (SUCCEEDED(hr)) hr = type->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        if (SUCCEEDED(hr)) hr = MFSetAttributeSize(type, MF_MT_FRAME_SIZE, width, height);
        if (SUCCEEDED(hr)) hr = MFSetAttributeRatio(type, MF_MT_FRAME_RATE, VideoWriter::FPS, 1);
        if (SUCCEEDED(hr)) hr = MFSetAttributeRatio(type, MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
        if (SUCCEEDED(hr)) hr = type->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT709);
        if (SUCCEEDED(hr)) hr = type->SetUINT32(MF_MT_VIDEO_PRIMARIES, MFVideoPrimaries_BT709);
        if (SUCCEEDED(hr)) hr = type->SetUINT32(MF_MT_TRANSFER_FUNCTION, MFVideoTransFunc_709);
        if (SUCCEEDED(hr)) hr = type->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235);
        return hr;
    }

    HRESULT createWriter(const MediaFoundation& mf, const std::wstring& path, const int width, const int height, const uint32_t bitrate,
                         const bool hardware, ComPtr<IMFSinkWriter>& writer, DWORD& stream)
    {
        writer.Reset();
        ComPtr<IMFAttributes> attributes;
        HRESULT hr = mf.createAttributes(&attributes, 3);
        if (SUCCEEDED(hr)) hr = attributes->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, hardware ? TRUE : FALSE);
        if (SUCCEEDED(hr)) hr = attributes->SetGUID(MF_TRANSCODE_CONTAINERTYPE, MFTranscodeContainerType_MPEG4);
        if (SUCCEEDED(hr)) hr = mf.createSinkWriter(path.c_str(), nullptr, attributes.Get(), &writer);

        ComPtr<IMFMediaType> output;
        if (SUCCEEDED(hr)) hr = mf.createMediaType(&output);
        if (SUCCEEDED(hr)) hr = setCommon(output.Get(), MFVideoFormat_H264, width, height);
        if (SUCCEEDED(hr)) hr = output->SetUINT32(MF_MT_AVG_BITRATE, bitrate);
        if (SUCCEEDED(hr)) hr = output->SetUINT32(MF_MT_MPEG2_PROFILE, eAVEncH264VProfile_Main);
        if (SUCCEEDED(hr)) hr = writer->AddStream(output.Get(), &stream);

        ComPtr<IMFMediaType> input;
        if (SUCCEEDED(hr)) hr = mf.createMediaType(&input);
        if (SUCCEEDED(hr)) hr = setCommon(input.Get(), MFVideoFormat_NV12, width, height);
        if (SUCCEEDED(hr)) hr = input->SetUINT32(MF_MT_DEFAULT_STRIDE, width);
        if (SUCCEEDED(hr)) hr = writer->SetInputMediaType(stream, input.Get(), nullptr);
        if (SUCCEEDED(hr)) hr = writer->BeginWriting();
        if (FAILED(hr))
            writer.Reset();
        return hr;
    }

    std::string toUtf8(const std::wstring& text)
    {
        const int size = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
        std::string out(size, 0);
        WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), size, nullptr, nullptr);
        return out;
    }

    // Duration kept in the "mvhd" box, which Media Foundation writes at the end of the file
    int readDuration(const fs::path& path, const uintmax_t size)
    {
        std::ifstream file(path, std::ios::binary);
        const auto length = static_cast<size_t>(std::min<uintmax_t>(size, 1024 * 1024));
        std::string data(length, 0);
        file.seekg(static_cast<std::streamoff>(size - length));
        if (!file.read(data.data(), static_cast<std::streamsize>(length)))
            return 0;

        const auto pos = data.rfind("mvhd");
        if (pos == std::string::npos || pos + 36 > data.size())
            return 0;

        const auto read = [&](const size_t offset, const int bytes) {
            uint64_t value = 0;
            for (int i = 0; i < bytes; ++i)
                value = value << 8 | static_cast<uint8_t>(data[pos + offset + i]);
            return value;
        };
        const bool wide = data[pos + 4] == 1;
        const uint64_t scale = wide ? read(24, 4) : read(16, 4);
        const uint64_t duration = wide ? read(28, 8) : read(20, 4);
        return scale ? static_cast<int>((duration + scale / 2) / scale) : 0;
    }

    std::wstring fullPath(const std::wstring& dir, const std::wstring& name)
    {
        std::error_code ec;
        const auto path = fs::absolute(fs::path(dir) / name, ec).make_preferred();
        return !ec && fs::is_regular_file(path, ec) ? path.wstring() : std::wstring{};
    }
}

VideoWriter::VideoWriter(std::wstring dir, std::wstring name, const int width, const int height, const uint32_t bitrate) :
    m_dir(std::move(dir)), m_name(std::move(name)), m_width(width), m_height(height), m_bitrate(bitrate)
{
    m_thread = std::thread([this] { run(); });
}

VideoWriter::~VideoWriter()
{
    finish();
    wait();
}

std::unique_ptr<VideoWriter::Frame> VideoWriter::takeFrame()
{
    std::scoped_lock l(m_mutex);
    if (!m_free.empty()) {
        auto frame = std::move(m_free.back());
        m_free.pop_back();
        return frame;
    }
    if (m_frames >= MAX_FRAMES)
        return nullptr;

    ++m_frames;
    auto frame = std::make_unique<Frame>();
    frame->pixels.resize(static_cast<size_t>(m_width) * m_height * 4);
    return frame;
}

void VideoWriter::push(std::unique_ptr<Frame> frame)
{
    {
        std::scoped_lock l(m_mutex);
        m_queue.push(std::move(frame));
    }
    m_condition.notify_one();
}

void VideoWriter::finish()
{
    {
        std::scoped_lock l(m_mutex);
        m_closing = true;
    }
    m_condition.notify_one();
}

void VideoWriter::wait()
{
    if (m_thread.joinable())
        m_thread.join();
}

std::string VideoWriter::getError()
{
    std::scoped_lock l(m_mutex);
    return m_error;
}

void VideoWriter::fail(const std::string& what, const long code)
{
    std::scoped_lock l(m_mutex);
    m_error = std::format("{} (0x{:08X})", what, static_cast<uint32_t>(code));
    m_failed = true;
}

// The system draws the mouse outside the game image, so it is added to the video
void VideoWriter::drawMouse(Frame& frame) const
{
    static constexpr const char* ARROW[] = {
        "X           ", "XX          ", "X.X         ", "X..X        ", "X...X       ", "X....X      ", "X.....X     ",
        "X......X    ", "X.......X   ", "X........X  ", "X.....XXXXX ", "X..X..X     ", "X.X X..X    ", "XX  X..X    ",
        "X    X..X   ", "     X..X   ", "      XX    " };

    if (frame.mouseX < 0 || frame.mouseY < 0)
        return;

    for (int row = 0; row < static_cast<int>(std::size(ARROW)); ++row) {
        for (int col = 0; ARROW[row][col]; ++col) {
            const int x = frame.mouseX + col;
            const int y = frame.mouseY + row;
            if (ARROW[row][col] == ' ' || x >= m_width || y >= m_height)
                continue;
            uint8_t* pixel = &frame.pixels[(static_cast<size_t>(m_height - 1 - y) * m_width + x) * 4];
            pixel[0] = pixel[1] = pixel[2] = ARROW[row][col] == 'X' ? 0 : 255;
        }
    }
}

// RGBA upside down -> NV12, BT.709 limited range
void VideoWriter::convert(const Frame& frame, uint8_t* out) const
{
    const auto row = [&](const int y) { return frame.pixels.data() + static_cast<size_t>(m_height - 1 - y) * m_width * 4; };

    for (int y = 0; y < m_height; ++y) {
        const uint8_t* in = row(y);
        uint8_t* luma = out + static_cast<size_t>(y) * m_width;
        for (int x = 0; x < m_width; ++x)
            luma[x] = static_cast<uint8_t>((47 * in[x * 4] + 157 * in[x * 4 + 1] + 16 * in[x * 4 + 2] + 4224) >> 8);
    }

    uint8_t* chroma = out + static_cast<size_t>(m_width) * m_height;
    for (int y = 0; y < m_height; y += 2) {
        const uint8_t* a = row(y);
        const uint8_t* b = row(y + 1);
        for (int x = 0; x < m_width; x += 2) {
            const int i = x * 4;
            const int red = a[i] + a[i + 4] + b[i] + b[i + 4];
            const int green = a[i + 1] + a[i + 5] + b[i + 1] + b[i + 5];
            const int blue = a[i + 2] + a[i + 6] + b[i + 2] + b[i + 6];
            *chroma++ = static_cast<uint8_t>((-26 * red - 86 * green + 112 * blue + 131584) >> 10);
            *chroma++ = static_cast<uint8_t>((112 * red - 102 * green - 10 * blue + 131584) >> 10);
        }
    }
}

void VideoWriter::run()
{
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    const HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);

    std::error_code ec;
    fs::create_directories(m_dir, ec);
    const fs::path final = fs::path(m_dir) / m_name;
    fs::path partial = final;
    partial += L".part"; // a video cut by a crash can't be played: it never gets the .mp4 name

    MediaFoundation mf;
    bool started = false;
    if (!mf.load()) {
        fail("Windows has no video encoder", 0);
    } else if (const HRESULT hr = mf.startup(MF_VERSION, MFSTARTUP_FULL); FAILED(hr)) {
        fail("Media Foundation", hr);
    } else {
        started = true;
    }

    if (started) {
        ComPtr<IMFSinkWriter> writer;
        DWORD stream = 0;
        // graphics card encoder first; the Windows one if the card has none
        HRESULT hr = createWriter(mf, partial.wstring(), m_width, m_height, m_bitrate, true, writer, stream);
        if (FAILED(hr))
            hr = createWriter(mf, partial.wstring(), m_width, m_height, m_bitrate, false, writer, stream);
        if (FAILED(hr))
            fail("Video encoder", hr);

        const DWORD bytes = m_width * m_height * 3 / 2;
        int64_t last = -1;
        while (SUCCEEDED(hr)) {
            std::unique_ptr<Frame> frame;
            {
                std::unique_lock l(m_mutex);
                m_condition.wait(l, [this] { return m_closing || !m_queue.empty(); });
                if (m_queue.empty())
                    break;
                frame = std::move(m_queue.front());
                m_queue.pop();
            }

            drawMouse(*frame);

            ComPtr<IMFMediaBuffer> buffer;
            ComPtr<IMFSample> sample;
            BYTE* data = nullptr;
            hr = mf.createMemoryBuffer(bytes, &buffer);
            if (SUCCEEDED(hr)) hr = buffer->Lock(&data, nullptr, nullptr);
            if (SUCCEEDED(hr)) {
                convert(*frame, data);
                hr = buffer->Unlock();
            }
            if (SUCCEEDED(hr)) hr = buffer->SetCurrentLength(bytes);
            if (SUCCEEDED(hr)) hr = mf.createSample(&sample);
            if (SUCCEEDED(hr)) hr = sample->AddBuffer(buffer.Get());
            last = std::max(last + 1, frame->time * 10);
            if (SUCCEEDED(hr)) hr = sample->SetSampleTime(last);
            if (SUCCEEDED(hr)) hr = sample->SetSampleDuration(10000000 / FPS);
            if (SUCCEEDED(hr)) hr = writer->WriteSample(stream, sample.Get());
            if (FAILED(hr))
                fail("Writing the video", hr);

            std::scoped_lock l(m_mutex);
            m_free.push_back(std::move(frame));
        }

        if (writer) {
            const HRESULT end = last >= 0 ? writer->Finalize() : E_ABORT;
            writer.Reset();
            if (SUCCEEDED(end))
                fs::rename(partial, final, ec);
            else if (!m_failed)
                fail("Closing the video", end);
            if (FAILED(end) || ec)
                fs::remove(partial, ec);
        }
        mf.shutdown();
    }

    if (SUCCEEDED(com))
        CoUninitialize();

    {
        std::scoped_lock l(m_mutex);
        m_queue = {};
        m_free.clear();
    }
    m_finished = true;
}

std::vector<std::string> VideoWriter::list(const std::wstring& dir)
{
    std::vector<std::string> out;
    std::error_code ec;
    for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code e;
        if (it->path().extension() != L".mp4" || !it->is_regular_file(e))
            continue;
        const auto size = it->file_size(e);
        const auto time = std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::clock_cast<std::chrono::system_clock>(it->last_write_time(e)).time_since_epoch()).count();
        out.push_back(std::format("{}|{}|{}|{}", toUtf8(it->path().filename().wstring()), size, time, readDuration(it->path(), size)));
    }
    return out;
}

bool VideoWriter::open(const std::wstring& dir, const std::wstring& name)
{
    const auto path = fullPath(dir, name);
    return !path.empty() && reinterpret_cast<intptr_t>(ShellExecuteW(nullptr, L"open", path.c_str(), nullptr, nullptr, SW_SHOWNORMAL)) > 32;
}

bool VideoWriter::show(const std::wstring& dir, const std::wstring& name)
{
    const auto path = fullPath(dir, name);
    if (path.empty())
        return false;
    const auto arguments = L"/select,\"" + path + L"\"";
    return reinterpret_cast<intptr_t>(ShellExecuteW(nullptr, L"open", L"explorer.exe", arguments.c_str(), nullptr, SW_SHOWNORMAL)) > 32;
}

// Same as "Copy" in the Explorer: Ctrl+V in Discord or WhatsApp attaches the file
bool VideoWriter::copyToClipboard(const std::wstring& dir, const std::wstring& name)
{
    const auto path = fullPath(dir, name);
    if (path.empty())
        return false;

    const size_t bytes = sizeof(DROPFILES) + (path.size() + 2) * sizeof(wchar_t);
    const HGLOBAL memory = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, bytes);
    if (!memory)
        return false;

    auto* drop = static_cast<DROPFILES*>(GlobalLock(memory));
    drop->pFiles = sizeof(DROPFILES);
    drop->fWide = TRUE;
    memcpy(reinterpret_cast<uint8_t*>(drop) + sizeof(DROPFILES), path.data(), path.size() * sizeof(wchar_t));
    GlobalUnlock(memory);

    // hidden window of this thread as owner: with none, EmptyClipboard makes SetClipboardData fail
    const HWND owner = CreateWindowExW(0, L"STATIC", nullptr, 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, nullptr, nullptr);
    bool ok = false;
    if (OpenClipboard(owner)) {
        EmptyClipboard();
        ok = SetClipboardData(CF_HDROP, memory) != nullptr;
        CloseClipboard();
    }
    if (!ok)
        GlobalFree(memory);
    if (owner)
        DestroyWindow(owner);
    return ok;
}

#endif
