#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <tuple>
#include <vector>

namespace owned {

struct CharacterPaneGlyphAsset {
    std::uint64_t identity = 0;
    std::uint64_t generation = 0;
    std::uint64_t revision = 0;
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::vector<std::uint8_t> coverage;
};

struct CharacterPaneGlyphQuad {
    std::shared_ptr<const CharacterPaneGlyphAsset> asset;
    std::size_t atlas_page_index = static_cast<std::size_t>(-1);
    RECT source{};
    RECT destination{};
    std::uint32_t color = 0;
    // Nonzero: the glyph was rasterized at the composed output size, in
    // output pixels per surface pixel. source is then in output pixels and is
    // placed 1:1 at the snapped output position of anchor, plus shift scaled
    // (both surface pixels), plus offset (output pixels), clipped to clip
    // (surface pixels). destination is its surface-space bound.
    float raster_scale = 0.0f;
    POINT anchor{};
    POINT shift{};
    POINT offset{};
    RECT clip{};
};

struct CharacterPaneTextFrame {
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::vector<CharacterPaneGlyphQuad> quads;
};

// A retained text frame placed smaller than recorded so its whole block fits
// the visible surface (item cards, s3-store): surface positions are
// scaled by scale about (center_x, top) so the whole block ends above bottom
// (the visible surface height). No line is left out (user rule: descriptions
// are never shortened), however small the block has to be placed.
struct CharacterPaneTextFit {
    float scale = 1.0f;
    float center_x = 0.0f, top = 0.0f, bottom = 0.0f;
};
// The fit of a recorded frame into visible_height surface rows: none (false)
// when every line already ends inside; else uniformly smaller until the
// whole block ends inside.
bool fit_retained_text_frame(const CharacterPaneTextFrame& frame,
    std::uint32_t visible_height, CharacterPaneTextFit& fit) noexcept;

enum class CharacterPaneTextFailure : std::uint8_t {
    none,
    dimensions,
    allocation,
    font,
    encoding,
    flags,
    layout,
    glyph,
    dc_transaction,
    submission,
};

const char* character_pane_text_failure_name(
    CharacterPaneTextFailure failure) noexcept;

#ifdef EID3D11_TESTING
struct CharacterPaneShapeTestResult {
    std::size_t source_characters = 0;
    std::size_t glyphs = 0;
    int width = 0;
    bool non_one_to_one = false;
    bool reordered = false;
};
#endif

// Owns bounded append-only glyph atlas pages, immutable published page
// snapshots, and one frame-local list of ordered glyph quads. Engine handles
// are never retained. Completed layouts of recently drawn strings are kept,
// keyed by font generation/slot/definition, format, rectangle size and text
// bytes, so an unchanged string is not measured and reshaped every frame. A
// layout unused for a full sweep interval, or of a retired font generation,
// is dropped. Font generation is published by the exact Init/Fini hooks.
class CharacterPaneOwnedText {
public:
    CharacterPaneOwnedText() = default;
    ~CharacterPaneOwnedText();
    CharacterPaneOwnedText(const CharacterPaneOwnedText&) = delete;
    CharacterPaneOwnedText& operator=(const CharacterPaneOwnedText&) = delete;

    void initialize_fonts(std::uint64_t generation) noexcept;
    void retire_fonts() noexcept;
    // raster_scale: output pixels per surface pixel this surface is expected
    // to be composed at. Layout, wrapping and the returned heights keep the
    // stock surface metrics; only glyph rasterization uses this size.
    // letter_spacing: item cards already have producer-owned line breaks;
    // preserve them and give output-size glyphs any extra advance that fits.
    bool begin_frame(std::uint32_t width, std::uint32_t height,
                     float raster_scale = 1.0f,
                     bool letter_spacing = false) noexcept;
    // An owned native-size copy for replay after the producer restores its
    // mutable font slot. Shares the existing definition-keyed font lifetime.
    HFONT font_from_definition(const LOGFONTW& definition,
                               std::uint32_t font_slot) noexcept;
    int draw(HFONT font, std::uint32_t font_slot, const char* text,
             const RECT& rectangle, UINT format, COLORREF color,
             bool shadow, bool& height_valid,
             LOGFONTW* selected_font = nullptr) noexcept;
    void finish_dc(bool success) noexcept;
    void fail(CharacterPaneTextFailure failure) noexcept;
    bool take(CharacterPaneTextFrame& frame) noexcept;
    void abort_frame() noexcept;

    bool frame_claimed() const noexcept { return frame_claimed_; }
    bool frame_complete() const noexcept {
        return frame_claimed_ && dc_finished_ &&
            failure_ == CharacterPaneTextFailure::none;
    }
    CharacterPaneTextFailure failure() const noexcept { return failure_; }
    // Card lines since the last call that stayed wider than their panel at
    // the minimum fitted size: margin (drawn into the panel margin) or cut
    // (wider than the surface even at 1 px, so letters are lost).
    enum class CardOverflow : std::uint8_t { none, margin, cut };
    CardOverflow take_card_overflow() noexcept {
        const CardOverflow overflowed = card_overflow_;
        card_overflow_ = CardOverflow::none;
        return overflowed;
    }
    std::uint64_t font_generation() const noexcept { return font_generation_; }
    std::size_t cached_glyphs() const noexcept { return glyphs_.size(); }
    std::size_t cached_glyph_bytes() const noexcept { return glyph_bytes_; }
    std::size_t frame_quads() const noexcept { return quads_.size(); }
#ifdef EID3D11_TESTING
    std::size_t test_frame_shape_calls() const noexcept {
        return frame_shape_calls_;
    }
    bool test_shape_wide(HFONT font, const wchar_t* text,
                         std::size_t length,
                         CharacterPaneShapeTestResult& result) noexcept;
#endif

private:
    struct FontDefinition {
        LOGFONTW value{};
        bool operator<(const FontDefinition& other) const noexcept;
    };
    struct GlyphKey {
        std::uint64_t font_generation = 0;
        std::uint32_t font_slot = 0;
        std::uint32_t raster_key = 0;
        std::uint16_t glyph = 0;
        FontDefinition font;
        bool operator<(const GlyphKey& other) const noexcept;
    };
    // A glyph's raster ink (origin x and black box width), as realize_glyph
    // would place it: fit_card_lines measures every trial size with it.
    struct GlyphInk {
        int left = 0;
        int width = 0;
    };
    struct GlyphMask {
        int left = 0;
        int top = 0;
        int width = 0;
        int height = 0;
        std::size_t page_index = static_cast<std::size_t>(-1);
        RECT source{};
    };
    struct ShapedRun {
        std::vector<std::uint16_t> glyphs;
        std::vector<int> advances;
        std::vector<UINT> order;
        std::vector<int> carets;
        int width = 0;
    };
    struct DisplayText {
        std::wstring text;
        std::vector<std::size_t> underlined;
    };
    struct Line {
        std::size_t start = 0;
        std::size_t length = 0;
        int width = 0;
        int ink_left = 0, ink_right = 0;
        ShapedRun shaped;
    };
    struct LayoutKey {
        std::uint64_t font_generation = 0;
        std::uint32_t font_slot = 0;
        UINT format = 0;
        LONG width = 0;
        LONG height = 0;
        LONG card_width = 0;
        // Card lines may use the surface margin: their fit depends on it.
        LONG surface_width = 0;
        // Card producer scope, at every raster key; zero for pane/chat text.
        std::uint32_t spacing = 0;
        std::string text;
        FontDefinition font;
        bool operator<(const LayoutKey& other) const noexcept;
    };
    struct TextLayout {
        FontDefinition font;
        DisplayText display;
        std::vector<Line> lines;
        int height = 0;
        LONG line_height = 0;
        LONG ascent = 0;
        std::uint64_t used_sweep = 0;
    };
    struct AtlasPage {
        std::uint32_t font_slot = 0;
        std::uint32_t next_x = 1;
        std::uint32_t next_y = 1;
        std::uint32_t row_height = 0;
        std::uint64_t modified_frame = 0;
        std::shared_ptr<CharacterPaneGlyphAsset> asset;
    };
    bool parse_text(const char* text, UINT format,
                    DisplayText& output) noexcept;
    bool shape_run(HDC dc, const wchar_t* text, std::size_t length,
                   ShapedRun& output) noexcept;
    bool layout_lines(HDC dc, const DisplayText& text, int maximum_width,
                      bool word_break, bool single_line, bool whole_words,
                      std::vector<Line>& lines) noexcept;
    bool fit_card_lines(HFONT font, std::uint32_t font_slot, int width,
                        UINT format, TextLayout& layout) noexcept;
    bool draw_line(HDC dc, const DisplayText& text, const Line& line,
                   int x, int baseline, int shift, COLORREF color,
                   const RECT& clip,
                   std::uint32_t font_slot, int underline_offset,
                   int& underlines, int tracking = 0,
                   int lead = 0) noexcept;
    bool realize_glyph(HDC dc, std::uint32_t font_slot,
                       std::uint16_t glyph, const GlyphMask*& output) noexcept;
    bool append_glyph(const GlyphMask& glyph, int pen_x, int baseline_y,
                      int shift, COLORREF color, const RECT& clip,
                      int extra = 0) noexcept;
    HFONT raster_font(HFONT font, std::uint32_t font_slot) noexcept;
    void release_raster_fonts() noexcept;
    bool append_line(int left, int right, int y, COLORREF color,
                     const RECT& clip) noexcept;
    bool place_glyph(std::uint32_t font_slot, std::uint32_t width,
                     std::uint32_t height, const std::uint8_t* coverage,
                     GlyphMask& mask) noexcept;
    bool make_page_mutable(std::size_t page_index) noexcept;
    bool allocate_page(std::uint32_t font_slot, std::uint32_t minimum_width,
                       std::uint32_t minimum_height,
                       std::size_t& page_index) noexcept;
    bool allocate_snapshot(std::uint64_t identity, std::uint64_t generation,
                           std::uint64_t revision, std::uint32_t width,
                           std::uint32_t height,
                           std::shared_ptr<CharacterPaneGlyphAsset>& asset) noexcept;
    bool ensure_measure_dc() noexcept;
    void sweep_layouts() noexcept;
    bool ensure_solid_asset() noexcept;

    std::uint64_t font_generation_ = 0;
    // The actual native font definition borrowed by the current draw. A
    // description can temporarily replace a slot within one generation.
    FontDefinition font_definition_;
    std::uint64_t next_page_identity_ = 1;
    std::uint64_t frame_token_ = 0;
    std::uint32_t width_ = 0;
    std::uint32_t height_ = 0;
    std::vector<CharacterPaneGlyphQuad> quads_;
    std::map<GlyphKey, GlyphMask> glyphs_;
    // Trial-size ink of glyphs not (yet) in the atlas; same key and lifetime.
    std::map<GlyphKey, GlyphInk> glyph_ink_;
    std::vector<AtlasPage> pages_;
    std::map<LayoutKey, TextLayout> layouts_;
    std::uint64_t layout_sweep_ = 1;
    std::uint64_t layout_sweep_ms_ = 0;
    std::shared_ptr<const CharacterPaneGlyphAsset> solid_asset_;
    std::size_t glyph_bytes_ = 0;
    float raster_scale_ = 1.0f;
    bool letter_spacing_ = false;
    CardOverflow card_overflow_ = CardOverflow::none;
    std::uint32_t raster_key_ = 0;
    // Owned replay/scaled copies; normal and temporary definitions coexist.
    std::map<std::tuple<std::uint32_t, std::uint32_t, FontDefinition>, HFONT> raster_fonts_;
    HDC measure_dc_ = nullptr;
    HBITMAP measure_bitmap_ = nullptr;
    HGDIOBJ measure_old_bitmap_ = nullptr;
    void* measure_bits_ = nullptr;
    CharacterPaneTextFailure failure_ = CharacterPaneTextFailure::none;
    bool frame_claimed_ = false;
    bool dc_finished_ = false;
#ifdef EID3D11_TESTING
    std::size_t frame_shape_calls_ = 0;
#endif
};

// Frames of text surfaces drawn once and presented on later frames (chat
// lines, item cards). Keyed by the proxy surface identity; each entry also records the
// surface content generation at publication so any later non-owned write to
// that surface makes the frame stale. Publishing the same surface again
// replaces the whole frame, which is the producer's clear-then-redraw. The
// surface's own destruction and font retirement retire entries.
class RetainedOwnedTextFrames {
public:
    enum class Lookup : std::uint8_t { absent, stale, ready };

    bool publish(std::uint64_t surface_id, std::uint64_t generation,
                 CharacterPaneTextFrame&& frame) noexcept;
    // Adds a later DC session's glyphs to a ready entry (the item card draws
    // its text over several sessions between clears). False, and the entry
    // retired, when it is absent or stale: its earlier content is unknown.
    bool append(std::uint64_t surface_id, std::uint64_t generation,
                CharacterPaneTextFrame&& frame) noexcept;
    Lookup find(std::uint64_t surface_id, std::uint64_t generation,
                const CharacterPaneTextFrame*& frame) noexcept;
    void retire(std::uint64_t surface_id) noexcept;
    void clear() noexcept { entries_.clear(); }
    std::size_t size() const noexcept { return entries_.size(); }

private:
    struct Entry {
        std::uint64_t generation = 0;
        CharacterPaneTextFrame frame;
    };
    std::map<std::uint64_t, Entry> entries_;
};

} // namespace owned
