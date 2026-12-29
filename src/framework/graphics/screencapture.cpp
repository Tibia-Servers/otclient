#include "screencapture.h"

#include "glutil.h"
#include "graphics.h"
#include "image.h"
#include <framework/core/asyncdispatcher.h>
#include <framework/core/resourcemanager.h>
#include <framework/platform/platformwindow.h>
#include <framework/stdext/string.h>

#ifdef _WIN32
#include <framework/platform/win32videowriter.h>
#endif

ScreenCapture g_screenCapture;

namespace {
    int64_t nowMicros()
    {
        return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    }
}

void ScreenCapture::screenshot(const std::string& file, const bool mapOnly, const bool beforeDeath)
{
    std::scoped_lock l(m_mutex);
    m_shots.push_back({ file.empty() ? "screenshot.png" : file, mapOnly, beforeDeath });
    m_busy = true;
}

void ScreenCapture::setArea(const Rect& area)
{
    std::scoped_lock l(m_mutex);
    m_area = area;
}

Rect ScreenCapture::getPixelArea(const bool mapOnly, const Size& size)
{
    const Rect full(0, 0, size);
    if (!mapOnly)
        return full;

    Rect area;
    {
        std::scoped_lock l(m_mutex);
        area = m_area;
    }

    const float density = g_window.getDisplayDensity();
    const Rect pixels(static_cast<int>(area.x() * density), static_cast<int>(area.y() * density),
                      static_cast<int>(area.width() * density), static_cast<int>(area.height() * density));
    const Rect clipped = full.intersection(pixels);
    return clipped.width() < 32 || clipped.height() < 32 ? full : clipped;
}

void ScreenCapture::saveShot(const Shot& shot, const Size& size)
{
    Size source = size;
#ifdef _WIN32
    bool fromPast = false;
    if (shot.beforeDeath) {
        const auto& past = m_past[m_pastIndex];
        if (past.fbo && past.time > 0 && nowMicros() - past.time < 3000000) {
            glBindFramebuffer(GL_READ_FRAMEBUFFER, past.fbo);
            source = past.size;
            fromPast = true;
        }
    }
#endif

    const Rect area = getPixelArea(shot.mapOnly, source);
    const auto pixels = std::make_shared<std::vector<uint8_t>>(static_cast<size_t>(area.width()) * area.height() * 4, 0);
    glPixelStorei(GL_PACK_ALIGNMENT, 4);
    // OpenGL counts rows from the bottom
    glReadPixels(area.x(), source.height() - area.y() - area.height(), area.width(), area.height(), GL_RGBA, GL_UNSIGNED_BYTE, pixels->data());

#ifdef _WIN32
    if (fromPast)
        glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
#endif

    g_asyncDispatcher->detach_task([size = area.size(), pixels, file = shot.file] {
        try {
            Image image(size, 4, pixels->data());
            image.flipVertically();
            image.setOpacity(255);
            image.savePNG(file);
        } catch (const std::exception& e) {
            g_logger.error("Can't do screenshot: {}", e.what());
        }
    });
}

void ScreenCapture::onFrame()
{
    if (!m_busy && !m_history)
        return;

    const Size size = g_graphics.getViewportSize();
    if (size.width() <= 0 || size.height() <= 0)
        return;

    std::vector<Shot> shots;
    {
        std::scoped_lock l(m_mutex);
        shots.swap(m_shots);
    }
    for (const auto& shot : shots)
        saveShot(shot, size);

#ifdef _WIN32
    updateHistory(size);

    std::optional<VideoRequest> request;
    {
        std::scoped_lock l(m_mutex);
        request.swap(m_videoRequest);
    }
    if (request)
        beginVideo(*request, size);

    if (m_recording) {
        if (m_stopRequest || m_writer->hasFailed())
            endVideo();
        else
            recordFrame(size);
    }

    std::scoped_lock l(m_mutex);
    m_busy = m_recording || m_videoRequest || !m_shots.empty();
#else
    std::scoped_lock l(m_mutex);
    m_busy = !m_shots.empty();
#endif
}

#ifndef _WIN32
bool ScreenCapture::startVideo(const std::string&, bool, bool) { return false; }
void ScreenCapture::stopVideo() {}
std::string ScreenCapture::getVideoState() { return {}; }
std::vector<std::string> ScreenCapture::getVideos() { return {}; }
bool ScreenCapture::openVideo(const std::string&) { return false; }
bool ScreenCapture::showVideo(const std::string&) { return false; }
bool ScreenCapture::copyVideo(const std::string&) { return false; }
void ScreenCapture::terminate() {}
#else

namespace {
    constexpr int64_t FRAME_TIME = 1000000 / VideoWriter::FPS;
    constexpr int64_t HISTORY_TIME = 100000;

    std::string videoDir() { return g_resources.getWriteDir() + "/videos/"; }

    // Only plain names of the videos folder, never paths
    bool isValidName(const std::string& name)
    {
        return name.size() > 4 && name.ends_with(".mp4") && name.find_first_of("/\\:*?\"<>|") == std::string::npos;
    }
}

void ScreenCapture::copyWindow(Target& target, const Rect& source, const Size& size)
{
    if (!target.fbo || target.size != size) {
        freeTarget(target);
        glGenFramebuffers(1, &target.fbo);
        glGenRenderbuffers(1, &target.color);
        glBindRenderbuffer(GL_RENDERBUFFER, target.color);
        glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA8, size.width(), size.height());
        glBindRenderbuffer(GL_RENDERBUFFER, 0);
        glBindFramebuffer(GL_FRAMEBUFFER, target.fbo);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, target.color);
        target.size = size;
    }

    const bool scissor = glIsEnabled(GL_SCISSOR_TEST);
    if (scissor)
        glDisable(GL_SCISSOR_TEST);

    // keep the proportions (the window may be resized while recording)
    const int windowHeight = g_graphics.getViewportSize().height();
    const float scale = std::min<float>(size.width() / static_cast<float>(source.width()), size.height() / static_cast<float>(source.height()));
    const int width = std::min<int>(std::lround(source.width() * scale), size.width());
    const int height = std::min<int>(std::lround(source.height() * scale), size.height());
    const int x = (size.width() - width) / 2;
    const int y = (size.height() - height) / 2;

    glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, target.fbo);
    if (width != size.width() || height != size.height()) {
        constexpr GLfloat black[] = { 0.f, 0.f, 0.f, 1.f };
        glClearBufferfv(GL_COLOR, 0, black);
    }

    const int bottom = windowHeight - source.y() - source.height();
    const bool sameSize = width == source.width() && height == source.height();
    glBlitFramebuffer(source.x(), bottom, source.x() + source.width(), bottom + source.height(),
                      x, y, x + width, y + height, GL_COLOR_BUFFER_BIT, sameSize ? GL_NEAREST : GL_LINEAR);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);

    if (scissor)
        glEnable(GL_SCISSOR_TEST);
}

void ScreenCapture::freeTarget(Target& target)
{
    if (target.fbo) {
        glDeleteFramebuffers(1, &target.fbo);
        glDeleteRenderbuffers(1, &target.color);
    }
    target = {};
}

// The server removes the character at the moment of death, so the death screenshot uses the last image with the character alive.
// It stays in the graphics card: nothing is read until a screenshot asks for it.
void ScreenCapture::updateHistory(const Size& size)
{
    if (!m_history) {
        for (auto& target : m_past) {
            if (target.fbo)
                freeTarget(target);
        }
        return;
    }

    const auto now = nowMicros();
    if (m_playerDead || now - m_past[m_pastIndex].time < HISTORY_TIME)
        return;

    const uint8_t next = 1 - m_pastIndex;
    copyWindow(m_past[next], Rect(0, 0, size), size);
    m_past[next].time = now;
    m_pastIndex = next;
}

bool ScreenCapture::startVideo(const std::string& name, const bool mapOnly, const bool compact)
{
    if (!isValidName(name))
        return false;

    std::scoped_lock l(m_mutex);
    if (m_videoRequest || (m_writer && !m_writer->isFinished()))
        return false;

    m_error.clear();
    m_stopRequest = false;
    m_videoRequest = VideoRequest{ name, mapOnly, compact };
    m_busy = true;
    return true;
}

void ScreenCapture::stopVideo()
{
    std::scoped_lock l(m_mutex);
    m_videoRequest.reset();
    m_stopRequest = true;
}

std::string ScreenCapture::getVideoState()
{
    std::scoped_lock l(m_mutex);
    if (m_videoRequest)
        return "starting";
    if (!m_writer)
        return "";
    if (m_writer->hasFailed())
        return "error: " + m_writer->getError();
    if (m_writer->isFinished())
        return "saved";
    return m_stopRequest ? "saving" : "recording";
}

void ScreenCapture::beginVideo(const VideoRequest& request, const Size& size)
{
    m_videoMapOnly = request.mapOnly;
    const Rect source = getPixelArea(m_videoMapOnly, size);

    // Reduce big screens; H.264 needs even sizes
    const int maxWidth = request.compact ? 1280 : 1920;
    const int maxHeight = request.compact ? 720 : 1080;
    const float scale = std::min<float>({ 1.f, maxWidth / static_cast<float>(source.width()), maxHeight / static_cast<float>(source.height()) });
    const Size videoSize(std::max(160, static_cast<int>(source.width() * scale) & ~1), std::max(160, static_cast<int>(source.height() * scale) & ~1));

    const double pixelsPerSecond = static_cast<double>(videoSize.width()) * videoSize.height() * VideoWriter::FPS;
    const auto bitrate = static_cast<uint32_t>(std::clamp(pixelsPerSecond * (request.compact ? 0.045 : 0.14), 700000., 9000000.));

    const auto writer = std::make_shared<VideoWriter>(stdext::utf8_to_utf16(videoDir()), stdext::utf8_to_utf16(request.name),
                                                      videoSize.width(), videoSize.height(), bitrate);
    {
        std::scoped_lock l(m_mutex);
        m_writer = writer;
    }

    for (auto& pixels : m_pixels) {
        glGenBuffers(1, &pixels.id);
        glBindBuffer(GL_PIXEL_PACK_BUFFER, pixels.id);
        glBufferData(GL_PIXEL_PACK_BUFFER, static_cast<GLsizeiptr>(videoSize.width()) * videoSize.height() * 4, nullptr, GL_STREAM_READ);
        pixels.time = -1;
    }
    glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);

    freeTarget(m_frame);
    m_frame.size = videoSize;
    m_pixelIndex = 0;
    m_videoStart = m_nextFrame = nowMicros();
    m_recording = true;
}

void ScreenCapture::recordFrame(const Size& size)
{
    const auto now = nowMicros();
    if (now < m_nextFrame)
        return;

    m_nextFrame += FRAME_TIME;
    if (m_nextFrame <= now)
        m_nextFrame = now + FRAME_TIME / 2;

    // The oldest of the three: the card finished it frames ago, so reading it does not stall the game
    auto& pixels = m_pixels[m_pixelIndex];
    deliver(pixels);
    m_pixelIndex = (m_pixelIndex + 1) % m_pixels.size();

    const Rect source = getPixelArea(m_videoMapOnly, size);
    const Size videoSize = m_frame.size;
    copyWindow(m_frame, source, videoSize);

    // mouse position inside the video
    const float density = g_window.getDisplayDensity();
    const Point mouse = g_window.getMousePosition();
    const float scale = std::min<float>(videoSize.width() / static_cast<float>(source.width()), videoSize.height() / static_cast<float>(source.height()));
    pixels.mouse = Point(static_cast<int>((mouse.x * density - source.x()) * scale + (videoSize.width() - source.width() * scale) / 2),
                         static_cast<int>((mouse.y * density - source.y()) * scale + (videoSize.height() - source.height() * scale) / 2));

    glBindFramebuffer(GL_READ_FRAMEBUFFER, m_frame.fbo);
    glBindBuffer(GL_PIXEL_PACK_BUFFER, pixels.id);
    glPixelStorei(GL_PACK_ALIGNMENT, 4);
    glReadPixels(0, 0, videoSize.width(), videoSize.height(), GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    pixels.time = now - m_videoStart;
}

void ScreenCapture::deliver(Pixels& pixels)
{
    if (pixels.time < 0)
        return;

    const auto bytes = static_cast<size_t>(m_frame.size.width()) * m_frame.size.height() * 4;
    if (auto frame = m_writer->takeFrame()) {
        glBindBuffer(GL_PIXEL_PACK_BUFFER, pixels.id);
        if (const void* data = glMapBufferRange(GL_PIXEL_PACK_BUFFER, 0, static_cast<GLsizeiptr>(bytes), GL_MAP_READ_BIT)) {
            memcpy(frame->pixels.data(), data, bytes);
            glUnmapBuffer(GL_PIXEL_PACK_BUFFER);
            frame->time = pixels.time;
            frame->mouseX = pixels.mouse.x;
            frame->mouseY = pixels.mouse.y;
            m_writer->push(std::move(frame));
        }
        glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    }
    pixels.time = -1;
}

void ScreenCapture::endVideo()
{
    for (size_t i = 0; i < m_pixels.size(); ++i)
        deliver(m_pixels[(m_pixelIndex + i) % m_pixels.size()]);

    for (auto& pixels : m_pixels) {
        glDeleteBuffers(1, &pixels.id);
        pixels = {};
    }
    freeTarget(m_frame);
    m_recording = false;
    m_writer->finish();
}

void ScreenCapture::terminate()
{
    m_history = false;
    if (m_recording)
        endVideo();

    if (m_writer)
        m_writer->wait(); // closing the game keeps the video

    for (auto& target : m_past)
        freeTarget(target);
}

std::vector<std::string> ScreenCapture::getVideos()
{
    return VideoWriter::list(stdext::utf8_to_utf16(videoDir()));
}

bool ScreenCapture::openVideo(const std::string& name)
{
    return isValidName(name) && VideoWriter::open(stdext::utf8_to_utf16(videoDir()), stdext::utf8_to_utf16(name));
}

bool ScreenCapture::showVideo(const std::string& name)
{
    return isValidName(name) && VideoWriter::show(stdext::utf8_to_utf16(videoDir()), stdext::utf8_to_utf16(name));
}

bool ScreenCapture::copyVideo(const std::string& name)
{
    return isValidName(name) && VideoWriter::copyToClipboard(stdext::utf8_to_utf16(videoDir()), stdext::utf8_to_utf16(name));
}
#endif
