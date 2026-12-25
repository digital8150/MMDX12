#pragma once
// The screen effects that decide what a frame looks like (never how fast or how clean it is drawn). Play mode's are part
// of AppSettings (ini), the studio's belong to the project (StudioDoc::look, .mmdxproj "look"). App::Look() returns
// the ones in effect; the viewport and every output read them from there.
#include <string>

#include "render/RenderTypes.h"

namespace mmdx {

struct ScreenLook {
    bool shadows = true, ssao = true, ssr = true, bloom = true;
    // そぼろ AutoLuminous convention: PMX materials the author marked (black specular, power >= 100) glow. Default on.
    bool autoLuminous = true;
    bool drawEdges = true;
    float exposure = 1.0f;     // 0.5 .. 2.0
    int rtgi = 0;              // real-time GI on the RayTraced path: 0 off, 1 / 2 / 3 = 1 / 2 / 4 paths per half-res pixel
    bool dof = false;
    float dofAperture = 1.0f;        // 0.2 .. 3.0
    bool volumetric = false;
    float volumetricDensity = 1.0f;  // 0.25 .. 4.0
    // Haze light shares (ini volumetricLightGain= / volumetricAmbientGain=): multiply every spot / point light's
    // in-scattering ("빛줄기 강도", 0..8) and the sun + sky's ("환경 산란", 0..2). 1 / 1 = the lights' own values. Shafts read
    // only when the sun / sky do not fill the whole medium: an arena wants a low ambient share and a high light gain.
    float volumetricLightGain = 1.0f;
    float volumetricAmbientGain = 1.0f;
    // "안개 범위" (ini volumetricRange=): the haze sphere's radius around the origin, 0 = automatic (the stage's
    // environment.fog.radius, else 180 grown to hold the lights that show in the haze), 50 .. 1000 = fixed.
    float volumetricRange = 0.0f;
    // S9c: offline GI computes the medium inside the paths (full) instead of the single-scatter pass (fast).
    bool volumetricFull = true;
    // S9: the fog's Henyey-Greenstein anisotropy (a stage "environment.fog.anisotropy" sets it); -1 = the built-in
    // constants of the volumetric pass (sun 0.55, punctual 0.3). Runtime only: the scene sets it, nothing saves it.
    float volumetricAnisotropy = -1.0f;
    bool bloomConvolution = false;
    float bloomIntensity = 0.35f;    // 0 .. 1.5
    float bloomThreshold = 1.1f;     // 0.2 .. 4
    BloomLook bloomLook;
    int bloomKernelPreset = 0;       // 0..3 = BloomKernelPreset(i), 4 = custom
    std::string colorLut;            // ColorLutEntry::id, empty = none
    float lutIntensity = 1.0f;       // 0 .. 1
    bool operator==(const ScreenLook&) const = default;
};

} // namespace mmdx
