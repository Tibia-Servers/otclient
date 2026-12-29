#pragma once

#ifdef _WIN32

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <queue>
#include <string>
#include <thread>
#include <vector>

// Writes an MP4 (H.264) with the encoder included in Windows (Media Foundation), in its own thread.
// The libraries are loaded when recording starts, so the client also opens on Windows editions that lack them.
class VideoWriter
{
public:
    static constexpr int FPS = 30;

    struct Frame
    {
        std::vector<uint8_t> pixels; // RGBA, first row at the bottom
        int64_t time{ 0 }; // microseconds
        int mouseX{ -1 };
        int mouseY{ -1 };
    };

    VideoWriter(std::wstring dir, std::wstring name, int width, int height, uint32_t bitrate);
    ~VideoWriter();

    // nullptr when the encoder is behind: that frame is skipped instead of slowing the game down
    std::unique_ptr<Frame> takeFrame();
    void push(std::unique_ptr<Frame> frame);

    void finish();
    void wait();
    bool isFinished() const { return m_finished; }
    bool hasFailed() const { return m_failed; }
    std::string getError();

    static std::vector<std::string> list(const std::wstring& dir); // "name|bytes|unix time|seconds"
    static bool open(const std::wstring& dir, const std::wstring& name);
    static bool show(const std::wstring& dir, const std::wstring& name);
    static bool copyToClipboard(const std::wstring& dir, const std::wstring& name);

private:
    void run();
    void fail(const std::string& what, long code);
    void drawMouse(Frame& frame) const;
    void convert(const Frame& frame, uint8_t* out) const;

    std::wstring m_dir;
    std::wstring m_name;
    int m_width;
    int m_height;
    uint32_t m_bitrate;

    std::mutex m_mutex;
    std::condition_variable m_condition;
    std::queue<std::unique_ptr<Frame>> m_queue;
    std::vector<std::unique_ptr<Frame>> m_free;
    int m_frames{ 0 };
    bool m_closing{ false };
    std::string m_error;
    std::atomic_bool m_finished{ false };
    std::atomic_bool m_failed{ false };
    std::thread m_thread;
};

#endif
