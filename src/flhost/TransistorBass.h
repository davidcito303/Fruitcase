// SPDX-License-Identifier: AGPL-3.0-or-later
// Copyright (C) 2026 David Álvarez (ported from Fruit2Live)
// How Fruit2Live plays Transistor Bass. Only that plugin uses this; every other one keeps Fruitcase's own behaviour.
#pragma once

#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>

namespace fruitcase::flhost::transistorbass
{

inline bool matches (const std::string& longName) { return longName.find ("Transistor") != std::string::npos; }

// Both pitches of a voice, in cents: one octave above the other plugins' (voicePitchCents).
constexpr float pitchCents (int midiNote) { return (float) ((midiNote - 48) * 100); }

// Soft saturation of the output: rounds off the peaks of the resonance instead of letting them clip.
inline float saturate (float x) { return std::tanh (x); }

// Equal-power panning (the other plugins get a linear one).
inline void computeLRVol (float& left, float& right, float pan, float volume)
{
    const float angle = (pan + 1.0f) * 0.25f * 3.14159265f;
    left = volume * std::cos (angle);
    right = volume * std::sin (angle);
}

// The answer to FHD_GetMixingTime / FHD_GetPlaybackTime. The low byte of format is one of the SDK's GT_ values.
inline double songTime (std::intptr_t format, double beats, double bpm)
{
    switch (format & 0xff)
    {
        case 1: case 2: case 3: return beats * 60000.0 / bpm; // milliseconds
        case 4:                 return beats * 96.0;          // ticks
        default:                return beats;
    }
}

// The answer to FHD_GetTimeMul: normal speed, as the bits of a float.
inline std::intptr_t timeMultiplier()
{
    const float one = 1.0f;
    std::int32_t bits = 0;
    std::memcpy (&bits, &one, sizeof bits);
    return bits;
}

} // namespace fruitcase::flhost::transistorbass
