/*
 * Copyright (c) 2010-2026 OTClient <https://github.com/edubart/otclient>
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
 * THE SOFTWARE.
 */

#include "garbagecollection.h"

#include "client/const.h"
#include "client/minimap.h"
#include "client/spriteappearances.h"
#include "client/thingtype.h"
#include "client/thingtypemanager.h"
#include "framework/graphics/declarations.h"
#include "framework/graphics/texture.h"
#include "framework/graphics/texturemanager.h"
#include "framework/graphics/animatedtexture.h"
#include "framework/luaengine/luainterface.h"
#include "framework/platform/platformwindow.h"

#ifdef ANDROID
#include <dlfcn.h>
#endif

constexpr uint32_t LUA_TIME = 15 * 60 * 1000; // 15min
#ifdef ANDROID
constexpr uint32_t TEXTURE_TIME = 30 * 1000; // Nemesisot 24-dic: en moviles, lo que ya no usa ninguna ventana se suelta antes
constexpr uint32_t TEXTURE_IDLE_TIME = 2 * 60 * 1000;
constexpr uint16_t THINGS_PER_CHECK = 4000; // con 500, una vuelta a todos los objetos tardaba mas de 3 minutos
#else
constexpr uint32_t TEXTURE_TIME = 5 * 60 * 1000; // 5min
constexpr uint32_t TEXTURE_IDLE_TIME = 10 * 60 * 1000; // 10min
constexpr uint16_t THINGS_PER_CHECK = 500;
#endif
#if defined(ANDROID) && !defined(__LP64__)
constexpr uint16_t THING_IDLE_TIME = 30 * 1000;
#else
constexpr uint16_t THING_IDLE_TIME = 60 * 1000;
#endif
constexpr uint32_t MINIMAP_IDLE_TIME = 30 * 1000;
constexpr uint32_t LOW_MEMORY_TIME = 10 * 1000;
#ifdef ANDROID
constexpr uint32_t THINGTYPE_TIME = 2 * 1000; // 2seg
constexpr uint16_t MAX_UNLOADS = 0xFFFF;
#else
constexpr uint32_t THINGTYPE_TIME = 250;
constexpr uint16_t MAX_UNLOADS = 25; // releasing hundreds at once froze the client for 50 ms
#endif

Timer low_memory_timer, lua_timer, texture_timer, drawpool_timer, thingtype_timer;

void GarbageCollection::poll() {
    if (canCheck(thingtype_timer, THINGTYPE_TIME)) {
        thingType();
        g_minimap.releaseIdle(MINIMAP_IDLE_TIME);
    }

    if (m_lowMemory.load(std::memory_order_relaxed) && canCheck(low_memory_timer, LOW_MEMORY_TIME)) {
        m_lowMemory.store(false, std::memory_order_relaxed);
        lowMemory();
    }

    if (canCheck(texture_timer, TEXTURE_TIME))
        texture(TEXTURE_IDLE_TIME);

    if (canCheck(lua_timer, LUA_TIME))
        lua();
}

void GarbageCollection::lua() {
    g_lua.collectGarbage();
}

void GarbageCollection::lowMemory() {
    static constexpr uint32_t IDLE_TIME = 3 * 1000;

    g_spriteAppearances.releaseSheets(0);
    for (const auto& category : g_things.m_thingTypes) {
        for (const auto& thing : category) {
            if (thing->hasTexture() && !thing->isLoading() && thing->getLastTimeUsage().ticksElapsed() > IDLE_TIME)
                thing->unload();
        }
    }
    texture(IDLE_TIME);
    lua();
#ifdef ANDROID
    // devuelve al sistema lo que se acaba de soltar; mallopt existe desde Android 8 y M_PURGE (-101) desde Android 9
    if (const auto fn = reinterpret_cast<int (*)(int, int)>(dlsym(RTLD_DEFAULT, "mallopt")))
        fn(-101, 0);
#endif
}

void GarbageCollection::texture(const uint32_t idle) {
    std::unique_lock l(g_textures.m_mutex);

    std::erase_if(g_textures.m_textures, [idle](const auto& item) {
        const auto& [key, tex] = item;
        return tex.use_count() == 1 && tex->m_lastTimeUsage.ticksElapsed() > idle;
    });

    std::erase_if(g_textures.m_animatedTextures, [idle](const TexturePtr& tex) {
        return tex.use_count() == 1 && tex->m_lastTimeUsage.ticksElapsed() > idle;
    });
}

void GarbageCollection::thingType() {
    static constexpr uint16_t
        IDLE_TIME = THING_IDLE_TIME, // Maximum time it can be idle, default 60 seconds.
        AMOUNT_PER_CHECK = THINGS_PER_CHECK; // maximum number of objects to be checked.

    static uint8_t category{ ThingLastCategory };
    static size_t index = 0;

    if (category == ThingLastCategory)
        category = ThingCategoryItem;

    const auto& thingTypes = g_things.m_thingTypes[category];
    const size_t limit = std::min<size_t>(index + AMOUNT_PER_CHECK, thingTypes.size());

    // Minimized nothing is drawn, so everything looks idle: what was on screen is kept until it is drawn again,
    // otherwise the map comes back black while it is read from disk.
    static constexpr ticks_t ON_SCREEN_TIME = 2 * 1000, RESTORE_TIME = 5 * 1000;
    static ticks_t hiddenSince = 0, restoredAt = 0;
    const ticks_t now = g_clock.millis();
    if (!g_window.isVisible()) {
        if (hiddenSince == 0 || restoredAt != 0)
            hiddenSince = now;
        restoredAt = 0;
    } else if (hiddenSince != 0) {
        if (restoredAt == 0)
            restoredAt = now;
        else if (now - restoredAt > RESTORE_TIME)
            hiddenSince = restoredAt = 0;
    }
    const auto wasOnScreen = [now](const ticks_t idle) {
        return hiddenSince != 0 && now - idle >= hiddenSince - ON_SCREEN_TIME;
    };

    uint16_t unloads = 0;
    while (index < limit && unloads < MAX_UNLOADS) {
        auto& thing = thingTypes[index];
        if (thing->hasTexture() && !thing->isLoading() && thing->getLastTimeUsage().ticksElapsed() > IDLE_TIME
            && !wasOnScreen(thing->getLastTimeUsage().ticksElapsed())) {
            thing->unload();
            ++unloads;
        }
        ++index;
    }

    if (index >= thingTypes.size()) {
        index = 0;
        ++category;
    }
}