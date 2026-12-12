// Portrait mode: synthetic background (and foreground) blur from a relative depth map. The depth comes from
// Depth-Anything-V2 on the Hexagon NPU, through org.xpeng.parts' depth service; this file only prepares the model's
// input and renders the blur. Method: portrait.cpp.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace xp::portrait {

/** A rectangle in normalized picture coordinates (0..1 of the picture as stored, before its EXIF rotation). */
struct RectF {
    float l, t, r, b;
};

struct Params {
    /** 0..1: the largest blur radius is blur * 2.5 % of the picture's long side. */
    float blur = 0.6f;
    /** The subject in normalized picture coordinates; negative: the largest face, else found in the depth map. */
    float focusX = -1.f, focusY = -1.f;
    /** Faces the camera found (normalized picture coordinates). */
    std::vector<RectF> faces;
    /**
     * Sharp band around the subject, behind it and in front of it, in inverse depth relative to the span from the
     * subject to the far end (0 = the subject, 1 = as far as the far end). On the subject's own surface it widens to
     * the depth range of that surface's sharp pixels (up to 0.15).
     */
    float behind = 0.05f, front = 0.08f;
    /** Relative inverse depth difference (beyond the band) at which the blur reaches its largest radius. */
    float range = 0.30f;
    /** The subject-to-far span is taken as at least this (normalized inverse depth). */
    float minSpan = 0.4f;
    /** Bokeh highlights: clipped highlights are made up to 1 + 3 * highlights times brighter before blurring. */
    float highlights = 1.f;
    /** Colour likeness for the edges (gamma RGB distance, 0..1 per channel): depth and matte follow colour edges. */
    float colorSigma = 0.08f;
    /**
     * The sharp/blurred matte follows the picture's colour edges within about this many working pixels (1/1000 of the
     * long side) of the depth's edge; matteEps: how much colour variance counts as an edge (0..1 colours).
     */
    int matteRadius = 6;
    float matteEps = 3e-4f;
    /** Development: intermediate maps are written here (PGM/PPM) when not empty. */
    std::string dumpDir;
};

/**
 * The depth model's input: the picture (RGBA8888, w x h, stride bytes per row) stretched to ow x oh and turned upright.
 * rotation: degrees clockwise that turn the picture upright (its EXIF orientation: 0, 90, 180, 270).
 */
void modelInput(const uint8_t* rgba, int w, int h, int stride, int rotation, uint8_t* out, int ow, int oh);

/**
 * Blurs the picture in place by its depth. depth: dw x dh floats from the model (upright, as [modelInput] made the
 * input; larger = nearer, any scale and offset). Returns a log line (timings, the subject and how it was chosen).
 */
std::string render(uint8_t* rgba, int w, int h, int stride, const float* depth, int dw, int dh, int rotation,
                   const Params& p);

} // namespace xp::portrait
