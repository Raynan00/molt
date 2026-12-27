// Direct2D and DirectWrite on a composition swapchain, so Mica shows through wherever nothing is drawn.
// All coordinates are device-independent pixels.
#pragma once
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <d2d1_3.h>
#include <d3d11.h>
#include <dcomp.h>
#include <dwrite_3.h>
#include <dxgi1_3.h>
#include <wrl/client.h>

#include <map>
#include <string>
#include <string_view>
#include <vector>

using Microsoft::WRL::ComPtr;

struct Color {
    float r = 0, g = 0, b = 0, a = 1;
    Color with(float alpha) const { return {r, g, b, a * alpha}; }
};
constexpr Color hex(unsigned v) { return {float(v >> 16 & 255) / 255, float(v >> 8 & 255) / 255, float(v & 255) / 255, 1}; }
constexpr Color mix(Color a, Color b, float t) {
    return {a.r + (b.r - a.r) * t, a.g + (b.g - a.g) * t, a.b + (b.b - a.b) * t, a.a + (b.a - a.a) * t};
}

// How much larger than Windows' own scale to draw (Ctrl + and -), and the resulting pixels per 96 units.
inline float ui_zoom = 1;
inline float window_dpi(HWND window) {
    UINT dpi = GetDpiForWindow(window);
    return float(dpi < 96 ? 96 : dpi) * ui_zoom;
}

struct Rect {
    float x = 0, y = 0, w = 0, h = 0;
    float right() const { return x + w; }
    float bottom() const { return y + h; }
    float cx() const { return x + w / 2; }
    float cy() const { return y + h / 2; }
    bool contains(float px, float py) const { return px >= x && py >= y && px < right() && py < bottom(); }
    Rect inset(float d) const { return {x + d, y + d, w - 2 * d, h - 2 * d}; }
};

enum class Font { text, strong, number, display, mono, icon };  // number and display have tabular figures

class Gfx {
public:
    explicit Gfx(HWND window);
    void resize();  // after WM_SIZE or a DPI change
    float width() const { return width_; }
    float height() const { return height_; }

    void begin();
    bool end();  // false if the device was lost; make a new Gfx

    void fill(Rect r, float radius, Color c);
    void outline(Rect r, float radius, Color c, float width = 1);  // drawn just inside r
    void shadow(Rect r, float radius, float dy, float blur, Color c);
    void circle(float x, float y, float radius, Color c);
    void arc(float x, float y, float radius, float fraction, float width, Color c);  // clockwise from the top
    void polyline(const std::vector<D2D1_POINT_2F>& points, Color c, float width);

    void text(std::string_view utf8, Font font, float size, Color c, float x, float y);
    void text_centered(std::string_view utf8, Font font, float size, Color c, Rect r);
    D2D1_SIZE_F measure(std::string_view utf8, Font font, float size);
    static float line_height(float size) { return float(int(size * 1.42f + 0.5f)); }

    void push(Rect clip, float opacity, bool clipped, float fade_top = 0, float fade_bottom = 0);
    void pop();
    void set_transform(const D2D1_MATRIX_3X2_F& m) { context_->SetTransform(m); }
    D2D1_MATRIX_3X2_F transform() const { D2D1_MATRIX_3X2_F m; context_->GetTransform(&m); return m; }

    // For the editor, which manages its own text layout.
    IDWriteFactory* dwrite() const { return dwrite_.Get(); }
    IDWriteTextFormat* format(Font font, float size);
    void draw(IDWriteTextLayout* layout, float x, float y, Color c);

private:
    ID2D1SolidColorBrush* brush(Color c);
    IDWriteTextLayout* layout(std::string_view utf8, Font font, float size);

    HWND window_;
    float width_ = 0, height_ = 0;
    ComPtr<ID3D11Device> d3d_;
    ComPtr<IDXGISwapChain1> swapchain_;
    ComPtr<ID2D1Factory1> d2d_;
    ComPtr<ID2D1DeviceContext> context_;
    ComPtr<ID2D1SolidColorBrush> brush_;
    ComPtr<ID2D1StrokeStyle> round_;
    ComPtr<IDCompositionDevice> composition_;
    ComPtr<IDCompositionTarget> target_;
    ComPtr<IDCompositionVisual> visual_;
    ComPtr<IDWriteFactory> dwrite_;
    ComPtr<IDWriteTypography> tabular_;
    std::wstring text_family_, display_family_, mono_family_, icon_family_;
    std::map<std::pair<Font, float>, ComPtr<IDWriteTextFormat>> formats_;
    std::map<std::string, ComPtr<IDWriteTextLayout>> layouts_;
    std::vector<bool> layers_;
};
