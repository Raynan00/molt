#include "gfx.hpp"

#include <algorithm>
#include <cmath>
#include <numbers>
#include <stdexcept>

static void check(HRESULT hr, const char* what) {
    if (FAILED(hr)) throw std::runtime_error(std::string("Graphics: ") + what + " failed");
}

static std::wstring wide(std::string_view s) {
    std::wstring w(size_t(MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), nullptr, 0)), 0);
    MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), w.data(), int(w.size()));
    return w;
}

Gfx::Gfx(HWND window) : window_(window) {
    UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags, nullptr, 0, D3D11_SDK_VERSION, &d3d_, nullptr, nullptr);
    if (FAILED(hr)) hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, flags, nullptr, 0, D3D11_SDK_VERSION, &d3d_, nullptr, nullptr);
    check(hr, "D3D11CreateDevice");

    ComPtr<IDXGIDevice1> dxgi;
    ComPtr<IDXGIAdapter> adapter;
    ComPtr<IDXGIFactory2> factory;
    check(d3d_.As(&dxgi), "IDXGIDevice");
    check(dxgi->GetAdapter(&adapter), "GetAdapter");
    check(adapter->GetParent(IID_PPV_ARGS(&factory)), "GetParent");
    dxgi->SetMaximumFrameLatency(1);

    RECT client;
    GetClientRect(window, &client);
    DXGI_SWAP_CHAIN_DESC1 desc{};
    desc.Width = UINT(std::max<LONG>(client.right, 1));
    desc.Height = UINT(std::max<LONG>(client.bottom, 1));
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.BufferCount = 2;
    desc.Scaling = DXGI_SCALING_STRETCH;
    desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;
    desc.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED;
    check(factory->CreateSwapChainForComposition(d3d_.Get(), &desc, nullptr, &swapchain_), "CreateSwapChainForComposition");

    check(DCompositionCreateDevice(dxgi.Get(), IID_PPV_ARGS(&composition_)), "DCompositionCreateDevice");
    check(composition_->CreateTargetForHwnd(window, TRUE, &target_), "CreateTargetForHwnd");
    check(composition_->CreateVisual(&visual_), "CreateVisual");
    visual_->SetContent(swapchain_.Get());
    target_->SetRoot(visual_.Get());
    composition_->Commit();

    check(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, IID_PPV_ARGS(&d2d_)), "D2D1CreateFactory");
    ComPtr<ID2D1Device> device;
    check(d2d_->CreateDevice(dxgi.Get(), &device), "ID2D1Factory1::CreateDevice");
    check(device->CreateDeviceContext(D2D1_DEVICE_CONTEXT_OPTIONS_NONE, &context_), "CreateDeviceContext");
    context_->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);  // ClearType needs an opaque background
    check(context_->CreateSolidColorBrush(D2D1::ColorF(0), &brush_), "CreateSolidColorBrush");
    check(d2d_->CreateStrokeStyle(D2D1::StrokeStyleProperties(D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND,
                                                              D2D1_LINE_JOIN_ROUND), nullptr, 0, &round_), "CreateStrokeStyle");

    check(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), &dwrite_), "DWriteCreateFactory");
    check(dwrite_->CreateTypography(&tabular_), "CreateTypography");
    tabular_->AddFontFeature({DWRITE_FONT_FEATURE_TAG_TABULAR_FIGURES, 1});
    ComPtr<IDWriteFontCollection> fonts;
    check(dwrite_->GetSystemFontCollection(&fonts), "GetSystemFontCollection");
    auto pick = [&](std::initializer_list<const wchar_t*> names) {
        for (auto* name : names) {
            UINT32 index;
            BOOL exists = FALSE;
            if (SUCCEEDED(fonts->FindFamilyName(name, &index, &exists)) && exists) return std::wstring(name);
        }
        return std::wstring(L"Segoe UI");
    };
    text_family_ = pick({L"Segoe UI Variable Text", L"Segoe UI"});
    display_family_ = pick({L"Segoe UI Variable Display", L"Segoe UI"});
    mono_family_ = pick({L"Cascadia Mono", L"Consolas"});
    icon_family_ = pick({L"Segoe Fluent Icons", L"Segoe MDL2 Assets"});
    resize();
}

void Gfx::resize() {
    RECT client;
    GetClientRect(window_, &client);
    UINT w = UINT(std::max<LONG>(client.right, 1)), h = UINT(std::max<LONG>(client.bottom, 1));
    context_->SetTarget(nullptr);
    check(swapchain_->ResizeBuffers(0, w, h, DXGI_FORMAT_UNKNOWN, 0), "ResizeBuffers");
    ComPtr<IDXGISurface> surface;
    check(swapchain_->GetBuffer(0, IID_PPV_ARGS(&surface)), "GetBuffer");
    float dpi = window_dpi(window_);
    ComPtr<ID2D1Bitmap1> bitmap;
    auto properties = D2D1::BitmapProperties1(D2D1_BITMAP_OPTIONS_TARGET | D2D1_BITMAP_OPTIONS_CANNOT_DRAW,
                                              D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED), dpi, dpi);
    check(context_->CreateBitmapFromDxgiSurface(surface.Get(), &properties, &bitmap), "CreateBitmapFromDxgiSurface");
    context_->SetTarget(bitmap.Get());
    context_->SetDpi(dpi, dpi);
    width_ = float(w) * 96 / dpi;
    height_ = float(h) * 96 / dpi;
}

void Gfx::begin() {
    context_->BeginDraw();
    context_->SetTransform(D2D1::Matrix3x2F::Identity());
    context_->Clear(D2D1::ColorF(0, 0));
}

bool Gfx::end() {
    if (FAILED(context_->EndDraw())) return false;
    HRESULT hr = swapchain_->Present(1, 0);
    return hr != DXGI_ERROR_DEVICE_REMOVED && hr != DXGI_ERROR_DEVICE_RESET;
}

ID2D1SolidColorBrush* Gfx::brush(Color c) {
    brush_->SetColor({c.r, c.g, c.b, c.a});
    return brush_.Get();
}

static D2D1_ROUNDED_RECT rounded(Rect r, float radius) {
    radius = std::min({radius, r.w / 2, r.h / 2});
    return {{r.x, r.y, r.right(), r.bottom()}, radius, radius};
}

void Gfx::fill(Rect r, float radius, Color c) {
    if (r.w <= 0 || r.h <= 0 || c.a <= 0) return;
    context_->FillRoundedRectangle(rounded(r, radius), brush(c));
}
void Gfx::outline(Rect r, float radius, Color c, float width) {
    if (r.w <= width || r.h <= width || c.a <= 0) return;
    context_->DrawRoundedRectangle(rounded(r.inset(width / 2), radius - width / 2), brush(c), width);
}
void Gfx::shadow(Rect r, float radius, float dy, float blur, Color c) {  // small blurs only: stacked translucent steps
    int steps = std::max(1, int(blur));
    for (int i = 0; i < steps; ++i) {
        float grow = blur / 2 - float(i) * blur / float(steps);
        Rect s = r.inset(-grow);
        s.y += dy;
        fill(s, radius + grow, c.with(1 / float(steps)));
    }
}
void Gfx::circle(float x, float y, float radius, Color c) { context_->FillEllipse({{x, y}, radius, radius}, brush(c)); }

void Gfx::arc(float x, float y, float radius, float fraction, float width, Color c) {
    if (fraction <= 0.001f) return;
    if (fraction >= 0.999f) { context_->DrawEllipse({{x, y}, radius, radius}, brush(c), width); return; }
    float angle = fraction * 2 * std::numbers::pi_v<float>;
    ComPtr<ID2D1PathGeometry> path;
    ComPtr<ID2D1GeometrySink> sink;
    if (FAILED(d2d_->CreatePathGeometry(&path)) || FAILED(path->Open(&sink))) return;
    sink->BeginFigure({x, y - radius}, D2D1_FIGURE_BEGIN_HOLLOW);
    sink->AddArc({{x + radius * std::sin(angle), y - radius * std::cos(angle)}, {radius, radius}, 0, D2D1_SWEEP_DIRECTION_CLOCKWISE,
                  fraction > 0.5f ? D2D1_ARC_SIZE_LARGE : D2D1_ARC_SIZE_SMALL});
    sink->EndFigure(D2D1_FIGURE_END_OPEN);
    sink->Close();
    context_->DrawGeometry(path.Get(), brush(c), width, round_.Get());
}

void Gfx::polyline(const std::vector<D2D1_POINT_2F>& points, Color c, float width) {
    if (points.size() < 2) return;
    ComPtr<ID2D1PathGeometry> path;
    ComPtr<ID2D1GeometrySink> sink;
    if (FAILED(d2d_->CreatePathGeometry(&path)) || FAILED(path->Open(&sink))) return;
    sink->BeginFigure(points[0], D2D1_FIGURE_BEGIN_HOLLOW);
    sink->AddLines(points.data() + 1, UINT32(points.size() - 1));
    sink->EndFigure(D2D1_FIGURE_END_OPEN);
    sink->Close();
    context_->DrawGeometry(path.Get(), brush(c), width, round_.Get());
}

IDWriteTextFormat* Gfx::format(Font font, float size) {
    auto& f = formats_[{font, size}];
    if (!f) {
        auto& family = font == Font::mono ? mono_family_ : font == Font::icon ? icon_family_ : font == Font::display ? display_family_ : text_family_;
        auto weight = font == Font::strong || font == Font::display ? DWRITE_FONT_WEIGHT_SEMI_BOLD : DWRITE_FONT_WEIGHT_NORMAL;
        check(dwrite_->CreateTextFormat(family.c_str(), nullptr, weight, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, size, L"", &f), "CreateTextFormat");
        f->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
        // Fixed line boxes, so a fallback font (emoji, CJK) can't shift a line.
        if (font != Font::icon) f->SetLineSpacing(DWRITE_LINE_SPACING_METHOD_UNIFORM, line_height(size), line_height(size) * 0.5f + size * 0.36f);
    }
    return f.Get();
}

IDWriteTextLayout* Gfx::layout(std::string_view utf8, Font font, float size) {
    if (layouts_.size() > 2000) layouts_.clear();
    std::string key = std::to_string(int(font)) + ',' + std::to_string(size) + ',';
    key += utf8;
    auto& l = layouts_[key];
    if (!l) {
        std::wstring w = wide(utf8);
        check(dwrite_->CreateTextLayout(w.data(), UINT32(w.size()), format(font, size), 10'000, 10'000, &l), "CreateTextLayout");
        if (font == Font::number || font == Font::display) l->SetTypography(tabular_.Get(), {0, UINT32(w.size())});
    }
    return l.Get();
}

D2D1_SIZE_F Gfx::measure(std::string_view utf8, Font font, float size) {
    DWRITE_TEXT_METRICS m{};
    layout(utf8, font, size)->GetMetrics(&m);
    return {m.widthIncludingTrailingWhitespace, font == Font::icon ? m.height : line_height(size)};
}
void Gfx::text(std::string_view utf8, Font font, float size, Color c, float x, float y) { draw(layout(utf8, font, size), x, y, c); }
void Gfx::text_centered(std::string_view utf8, Font font, float size, Color c, Rect r) {
    auto s = measure(utf8, font, size);
    text(utf8, font, size, c, r.cx() - s.width / 2, r.cy() - s.height / 2);
}
void Gfx::draw(IDWriteTextLayout* layout, float x, float y, Color c) {
    context_->DrawTextLayout({x, y}, layout, brush(c), D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
}

void Gfx::push(Rect clip, float opacity, bool clipped, float fade_top, float fade_bottom) {
    D2D1_RECT_F r = clipped ? D2D1_RECT_F{clip.x, clip.y, clip.right(), clip.bottom()} : D2D1::InfiniteRect();
    bool fades = fade_top > 0.5f || fade_bottom > 0.5f, layer = opacity < 0.999f || fades;
    ComPtr<ID2D1LinearGradientBrush> mask;
    if (fades) {
        float top = std::min(fade_top / clip.h, 0.5f), bottom = std::min(fade_bottom / clip.h, 0.5f);
        D2D1_GRADIENT_STOP stops[] = {{0, {0, 0, 0, top > 0 ? 0.f : 1.f}}, {top, {0, 0, 0, 1}}, {1 - bottom, {0, 0, 0, 1}}, {1, {0, 0, 0, bottom > 0 ? 0.f : 1.f}}};
        ComPtr<ID2D1GradientStopCollection> ramp;
        if (SUCCEEDED(context_->CreateGradientStopCollection(stops, 4, &ramp)))
            context_->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties({0, clip.y}, {0, clip.bottom()}), ramp.Get(), &mask);
    }
    if (layer) context_->PushLayer(D2D1::LayerParameters1(r, nullptr, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE, D2D1::IdentityMatrix(), opacity, mask.Get()), nullptr);
    else context_->PushAxisAlignedClip(r, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    layers_.push_back(layer);
}
void Gfx::pop() {
    if (layers_.back()) context_->PopLayer();
    else context_->PopAxisAlignedClip();
    layers_.pop_back();
}
