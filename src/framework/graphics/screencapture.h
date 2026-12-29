#pragma once

#include "declarations.h"
#include <framework/util/rect.h>

class VideoWriter;

// Screenshots and video recording. Everything that touches OpenGL runs in onFrame(), called by the main thread once the
// frame is complete and BEFORE swapping: after swapBuffers the back buffer is undefined (that gave black screenshots).
class ScreenCapture
{
public:
    // Any thread
    void screenshot(const std::string& file, bool mapOnly, bool beforeDeath);
    void setArea(const Rect& area); // map area, in UI coordinates
    void setHistory(bool enabled) { m_history = enabled; }
    void setPlayerDead(bool dead) { m_playerDead = dead; }

    bool startVideo(const std::string& name, bool mapOnly, bool compact);
    void stopVideo();
    std::string getVideoState();

    std::vector<std::string> getVideos();
    bool openVideo(const std::string& name);
    bool showVideo(const std::string& name);
    bool copyVideo(const std::string& name);

    // Main thread
    void onFrame();
    void terminate();

private:
    struct Shot
    {
        std::string file;
        bool mapOnly{ false };
        bool beforeDeath{ false };
    };

    struct VideoRequest
    {
        std::string name;
        bool mapOnly{ false };
        bool compact{ false };
    };

    void saveShot(const Shot& shot, const Size& size);
    Rect getPixelArea(bool mapOnly, const Size& size);

    std::mutex m_mutex;
    std::vector<Shot> m_shots;
    Rect m_area;
    std::atomic_bool m_history{ false };
    std::atomic_bool m_playerDead{ false };
    std::atomic_bool m_busy{ false }; // there may be something to do besides the history

#ifdef _WIN32
    struct Target
    {
        uint32_t fbo{ 0 };
        uint32_t color{ 0 };
        Size size;
        int64_t time{ 0 };
    };

    struct Pixels
    {
        uint32_t id{ 0 };
        int64_t time{ -1 };
        Point mouse;
    };

    void copyWindow(Target& target, const Rect& source, const Size& size);
    void freeTarget(Target& target);
    void updateHistory(const Size& size);
    void beginVideo(const VideoRequest& request, const Size& size);
    void recordFrame(const Size& size);
    void deliver(Pixels& pixels);
    void endVideo();

    std::array<Target, 2> m_past;
    uint8_t m_pastIndex{ 0 };

    std::optional<VideoRequest> m_videoRequest;
    std::atomic_bool m_stopRequest{ false };
    std::shared_ptr<VideoWriter> m_writer;
    bool m_recording{ false };
    bool m_videoMapOnly{ false };
    Target m_frame;
    std::array<Pixels, 3> m_pixels;
    uint8_t m_pixelIndex{ 0 };
    int64_t m_videoStart{ 0 };
    int64_t m_nextFrame{ 0 };
    std::string m_error;
#endif
};

extern ScreenCapture g_screenCapture;
