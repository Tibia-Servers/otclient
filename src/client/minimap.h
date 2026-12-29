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

#pragma once

#include "declarations.h"
#include <framework/graphics/declarations.h>
#include <framework/util/spinlock.h>

constexpr uint8_t MMBLOCK_SIZE = 64;
constexpr uint8_t OTMM_VERSION = 1;
constexpr uint32_t OTMM_SIGNATURE = 0x4D4d544F;

enum MinimapTileFlags
{
    MinimapTileWasSeen = 1,
    MinimapTileNotPathable = 2,
    MinimapTileNotWalkable = 4,
    MinimapTileEmpty = 8
};

#pragma pack(push,1) // disable memory alignment
struct MinimapTile
{
    uint8_t flags{ 0 };
    uint8_t color{ 255 };
    uint8_t speed{ 10 };
    bool hasFlag(const MinimapTileFlags flag) const { return flags & flag; }
    int getSpeed() const { return speed * 10; }
    bool operator==(const MinimapTile& other) const { return color == other.color && flags == other.flags && speed == other.speed; }
    bool operator!=(const MinimapTile& other) const { return !(*this == other); }
};

#pragma pack(pop)

// Nemesisot 24-dic: las casillas (12 KB por bloque, mas de 10000 bloques) se guardan comprimidas y solo se abren las que se
// usan. Todo se toca con Minimap::m_lock puesto.
class MinimapBlock
{
public:
    using Tiles = std::array<MinimapTile, MMBLOCK_SIZE* MMBLOCK_SIZE>;

    void update();
    void updateTile(int x, int y, const MinimapTile& tile);
    MinimapTile& getTile(const int x, const int y) { return getTiles()[getTileIndex(x, y)]; }
    uint32_t getTileIndex(const int x, const int y) { return ((y % MMBLOCK_SIZE) * MMBLOCK_SIZE) + (x % MMBLOCK_SIZE); }
    const TexturePtr& getTexture() { return m_texture; }
    Tiles& getTiles();
    void setPacked(const uint8_t* data, size_t len);
    const std::vector<uint8_t>& pack();
    bool release(ticks_t now, ticks_t idle); // true si ya no tiene nada abierto
    void mustUpdate() { m_mustUpdate = true; }
    void setDirty() { m_dirty = true; }
    void justDrawn(const ticks_t now) { m_lastDraw = now; }
    void justSaw() { m_wasSeen = true; }
    bool wasSeen() const { return m_wasSeen; }
private:
    TexturePtr m_texture;
    std::unique_ptr<Tiles> m_tiles;
    std::vector<uint8_t> m_packed;
    ticks_t m_lastUse{ 0 };
    ticks_t m_lastDraw{ 0 };

    bool m_mustUpdate{ true };
    bool m_wasSeen{ false };
    bool m_dirty{ false };
    bool m_listed{ false };

    friend class Minimap;
};

using MinimapBlock_ptr = std::shared_ptr<MinimapBlock>;

class Minimap
{
public:
    void init();
    void terminate();

    void clean();

    void draw(const Rect& screenRect, const Position& mapCenter, float scale, const Color& color);
    Point getTilePoint(const Position& pos, const Rect& screenRect, const Position& mapCenter, float scale);
    Position getTilePosition(const Point& point, const Rect& screenRect, const Position& mapCenter, float scale);
    Rect getTileRect(const Position& pos, const Rect& screenRect, const Position& mapCenter, float scale);

    void updateTile(const Position& pos, const TilePtr& tile);
    MinimapTile getTile(const Position& pos);
    void releaseIdle(ticks_t idle);
    std::pair<bool, MinimapTile> threadGetTile(const Position& pos);

    bool loadImage(const std::string& fileName, const Position& topLeft, float colorFactor);
    void saveImage(const std::string& fileName, const Rect& mapRect);
    bool loadOtmm(const std::string& fileName);
    void saveOtmm(const std::string& fileName);

private:
    Rect calcMapRect(const Rect& screenRect, const Position& mapCenter, float scale) const;
    // con m_lock puesto
    MinimapBlock* findBlock(const Position& pos)
    {
        if (pos.z >= m_tileBlocks.size())
            return nullptr;
        const auto it = m_tileBlocks[pos.z].find(getBlockIndex(pos));
        if (it == m_tileBlocks[pos.z].end())
            return nullptr;
        return listBlock(it->second);
    }
    MinimapBlock& getBlock(const Position& pos)
    {
        auto& ptr = m_tileBlocks[pos.z][getBlockIndex(pos)];
        if (!ptr)
            ptr = std::make_shared<MinimapBlock>();
        return *listBlock(ptr);
    }
    MinimapBlock* listBlock(const MinimapBlock_ptr& block)
    {
        if (!block->m_listed) {
            block->m_listed = true;
            m_openBlocks.emplace_back(block);
        }
        return block.get();
    }
    Point getBlockOffset(const Point& pos)
    {
        return {
            pos.x - pos.x % MMBLOCK_SIZE,
                     pos.y - pos.y % MMBLOCK_SIZE
        };
    }
    Position getIndexPosition(const int index, const int z)
    {
        return {
            (index % (65536 / MMBLOCK_SIZE)) * MMBLOCK_SIZE,
                        (index / (65536 / MMBLOCK_SIZE)) * MMBLOCK_SIZE, static_cast<uint8_t>(z)
        };
    }
    uint32_t getBlockIndex(const Position& pos) { return ((pos.y / MMBLOCK_SIZE) * (65536 / MMBLOCK_SIZE)) + (pos.x / MMBLOCK_SIZE); }
    std::vector<std::unordered_map<uint32_t, MinimapBlock_ptr>> m_tileBlocks;
    std::vector<MinimapBlock_ptr> m_openBlocks; // con casillas o textura en memoria
    std::mutex m_lock;
};

extern Minimap g_minimap;
