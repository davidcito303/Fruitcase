// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 David Álvarez (ported from Fruit2Live)
// Notes clicked on the piano inside an FL plugin's own window. The plugin reports them on the GUI thread and expects
// the host to play them; this hands them to the audio thread without locks or allocations.
#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>

namespace fruitcase::flhost
{

struct PianoNote { int note = 0; int velocity = 0; }; // velocity 0 = key released

// One writer (GUI thread), one reader (audio thread).
class PluginPianoNotes
{
public:
    // FHD_NoteOn: velocity in value, 0 or less when the plugin has none.
    void noteOn (std::intptr_t index, std::intptr_t value)
    {
        push (noteOf (index), value > 0 ? velocityOf (value) : kDefaultVelocity);
    }

    // FHD_NoteOff
    void noteOff (std::intptr_t index) { push (noteOf (index), 0); }

    // FHD_NoteOnOff: velocity in value, 0 or less = key released.
    void noteOnOff (std::intptr_t index, std::intptr_t value) { push (noteOf (index), velocityOf (value)); }

    bool pop (PianoNote& n)
    {
        const auto r = readPos.load (std::memory_order_relaxed);
        if (r == writePos.load (std::memory_order_acquire)) return false;
        n = ring[r];
        readPos.store ((r + 1) % ring.size(), std::memory_order_release);
        return true;
    }

private:
    static constexpr int kDefaultVelocity = 100;

    // The low word is the key; the high word is its colour.
    static int noteOf (std::intptr_t index) { return (int) (index & 0xffff); }
    static int velocityOf (std::intptr_t v) { return v <= 0 ? 0 : v > 127 ? 127 : (int) v; }

    void push (int note, int velocity)
    {
        if (note > 131) return; // FL's highest key
        const auto w = writePos.load (std::memory_order_relaxed);
        const auto next = (w + 1) % ring.size();
        if (next == readPos.load (std::memory_order_acquire)) return; // full: the audio isn't running
        ring[w] = { note, velocity };
        writePos.store (next, std::memory_order_release);
    }

    std::array<PianoNote, 256> ring {};
    std::atomic<std::size_t> writePos { 0 }, readPos { 0 };
};

} // namespace fruitcase::flhost
