#pragma once

#include <array>
#include <cstdint>

namespace owned {

// Renderer highlight policy for one frame sample (VisualTickValues::highlight).
// Zero keeps the native emissive rules exactly; each bit is a renderer decision.
enum : std::uint8_t {
    kHighlightSelected = 1,         // selected units show the native white highlight
    kHighlightStripPreselect = 2,   // a preselected (briefing) unit drops its white push
    kHighlightHover = 4,            // the game's current cursor target gets the hover lift
};
// Bits 3-4 of the same byte: the Alt interact overlay class (0 none,
// 1 usable object, 2 corpse or ground loot), drawn as a flat fill through
// walls (native_instance_flags.h native_overlay_shift). Never an emissive change.
constexpr unsigned kHighlightOverlayShift = 3;
enum : std::uint8_t { kOverlayNone = 0, kOverlayUsable = 1, kOverlayCorpse = 2 };

// Hover lifts emissive this far toward white: brighter but still lit and
// shadowed, so it reads as softer than the flat native selection white.
constexpr float kHoverEmissiveLift = 0.35f;

// Object flags (supported game.exe, CObject3D): OBJ_SELECTED and OBJ_PRESELECTED.
constexpr std::uint32_t kSelectedObjectFlag = 0x10u;
constexpr std::uint32_t kPreselectedObjectFlag = 0x100u;

struct HighlightMaterial {
    std::array<float, 4> emissive{};
    std::array<float, 4> previous{};   // saved below the latest native Highlight(TRUE)
    std::array<float, 4> oldest{};     // bottom of the native highlight stack
    bool has_previous = false;
    bool has_oldest = false;
};

// Emissive for one material. Every native Highlight(TRUE) pushes the prior
// emissive and writes RGB 1.0 (game.exe 51C9F0). Selection pushes once through
// Preselect unless the object is already preselected; timed effects, briefing
// preselection and quest/light-on Preselect push independently.
inline std::array<float, 4> visual_highlight_emissive(std::uint32_t object_flags,
    bool unit, bool timed_highlight, bool quest_light, std::uint8_t policy,
    const HighlightMaterial& material) noexcept {
    const bool selected = unit && (object_flags & kSelectedObjectFlag) != 0;
    const bool preselected = unit && (object_flags & kPreselectedObjectFlag) != 0;
    const bool white = material.emissive[0] == 1.0f && material.emissive[1] == 1.0f &&
        material.emissive[2] == 1.0f && material.has_previous;
    std::array<float, 4> result = material.emissive;
    if (white) {
        if (quest_light && unit) {
            // The quest light's own Preselect(TRUE) can precede Select(TRUE).
            // Keep explicit timed and drag highlights; otherwise the oldest
            // saved material is the authored one beneath those white pushes.
            if (!timed_highlight && !preselected)
                result = selected && material.has_oldest ? material.oldest : material.previous;
        } else if (selected) {
            // More than one native white push can leave the previous value
            // white too. With selection as the only active highlight, use
            // the authored value below those pushes; keep explicit effects.
            result = !timed_highlight && !preselected && material.has_oldest
                ? material.oldest : material.previous;
        } else if (unit && !timed_highlight && !preselected) {
            // A white push with no active reason (not selected, preselected,
            // timed or quest lit). XXX-MOD's XXXM.exe pushes Highlight(TRUE)
            // on each party unit's head and body materials at load (flags
            // 0x82) and no Highlight(FALSE) pops it: every later deselect
            // left them white (probe, save937 zonezero, 2026-12-08). The
            // authored value lies below.
            result = material.has_oldest ? material.oldest : material.previous;
        }
        if ((policy & kHighlightStripPreselect) && preselected && !selected && !timed_highlight)
            result = quest_light && material.has_oldest ? material.oldest : material.previous;
    }
    if ((policy & kHighlightSelected) && selected)
        result = {1.0f, 1.0f, 1.0f, material.emissive[3]};
    if (policy & kHighlightHover)
        for (unsigned channel = 0; channel < 3; ++channel)
            result[channel] += (1.0f - result[channel]) * kHoverEmissiveLift;
    return result;
}

// The material's own emissive under the game's white highlight pushes: what the
// surface emits. A highlight is a marker for the player, not light: ray traced
// lighting reads this value, never the highlighted one.
inline std::array<float, 4> visual_authored_emissive(const HighlightMaterial& material) noexcept {
    const bool white = material.emissive[0] == 1.0f && material.emissive[1] == 1.0f &&
        material.emissive[2] == 1.0f && material.has_previous;
    return !white ? material.emissive : material.has_oldest ? material.oldest : material.previous;
}
// A highlighted emissive carries the authored one in its unused fourth
// component: -(1 + 8 bits a channel), exact in a float. Zero or above: the
// colour is the authored one.
inline float visual_pack_authored_emissive(const std::array<float, 4>& authored) noexcept {
    const auto byte = [](float value) {
        return static_cast<std::uint32_t>((value > 0.0f ? (value < 1.0f ? value : 1.0f) : 0.0f) * 255.0f + 0.5f);
    };
    return -static_cast<float>(1u + (byte(authored[0]) | (byte(authored[1]) << 8) | (byte(authored[2]) << 16)));
}
inline void visual_emitted_colour(const float emissive[4], float emitted[3]) noexcept {
    if (emissive[3] < 0.0f) {
        const auto packed = static_cast<std::uint32_t>(-emissive[3]) - 1u;
        for (unsigned channel = 0; channel < 3; ++channel)
            emitted[channel] = static_cast<float>((packed >> (8u * channel)) & 255u) / 255.0f;
    } else {
        for (unsigned channel = 0; channel < 3; ++channel) emitted[channel] = emissive[channel];
    }
}

// Cursor modes (supported game.exe CI3DCursor +0x18, A3Cursor ECursorType).
enum : std::int32_t {
    kCursorDefault = 0, kCursorAttack = 1, kCursorSpell = 2, kCursorUse = 4,
    kCursorTalk = 14, kCursorAttackHead = 16, kCursorAttackRightLeg = 21,
    kCursorSteal = 24,
};

enum class HoverTarget : std::uint8_t { none, unit, picked_object };

// Which target the mission's cursor decision (the mission screen action check,
// game.exe 639EF0) named. A visible unit is its UNIT_VISIBLE-filtered argument;
// without one, every CT_USE branch picked its object with PickFirstMapObject.
inline HoverTarget mission_hover_target(std::int32_t cursor_mode, bool visible_unit) noexcept {
    if (cursor_mode == kCursorUse)
        return visible_unit ? HoverTarget::unit : HoverTarget::picked_object;
    const bool unit_mode = cursor_mode == kCursorAttack || cursor_mode == kCursorSpell ||
        cursor_mode == kCursorSteal ||
        (cursor_mode >= kCursorAttackHead && cursor_mode <= kCursorAttackRightLeg);
    return unit_mode && visible_unit ? HoverTarget::unit : HoverTarget::none;
}

// A living unit is a hovered character; a corpse, lever, chest or trap is an
// interactable object.
inline bool hover_highlight_enabled(bool unit, bool dead, bool characters, bool objects) noexcept {
    return unit && !dead ? characters : objects;
}

} // namespace owned
