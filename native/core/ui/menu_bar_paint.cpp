#include "ui/menu_bar.h"

#include "localization.h"
#include "log.h"
#include "render/ui_font.h"
#include "render/wifi_glyph.h"
#include "shell/tray_model.h"
#include "ui/popup_theme.h"
#include "ui/widget_faces.h"

#include <algorithm>
#include <array>
#include <cmath>

namespace atrium {

namespace {

constexpr UINT_PTR kTipTimer = 0x4D33;
constexpr UINT kTipDelayMs = 350;

D2D1_COLOR_F Rgba(uint32_t rgb, float a) { return D2D1::ColorF(rgb, a); }

bool SameTraySlotBinding(const TrayIcon* a, const TrayIcon* b)
{
    if (!a || !b)
        return a == b;
    return a->hostKey == b->hostKey && a->recordId == b->recordId && a->pid == b->pid;
}

std::wstring Degrees(float t) { return std::to_wstring(int(std::lround(t))) + L"°"; }

std::wstring Percent(const SystemStatus& s) { return s.batteryPercent < 0 ? std::wstring() : std::to_wstring(s.batteryPercent) + L"%"; }

std::wstring SlotKey(size_t slot) { return L"menubar-mask|" + std::to_wstring(slot); }

// FillOpacityMask samples linearly. Average larger sources first, or one-pixel strokes
// and gaps in small tray logos can disappear entirely at 100% scaling.
IconImage ReduceMask(const IconImage& mask, float sizePx)
{
    const int step = std::max(1, int(std::lround(std::max(mask.width, mask.height) / sizePx)));
    if (step == 1)
        return mask;
    const int w = (mask.width + step - 1) / step, h = (mask.height + step - 1) / step;
    std::vector<uint8_t> data(size_t(w) * h * 4);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            int sum = 0;
            const int endY = std::min((y + 1) * step, mask.height), endX = std::min((x + 1) * step, mask.width);
            for (int j = y * step; j < endY; ++j)
                for (int i = x * step; i < endX; ++i)
                    sum += mask.Bytes()[(size_t(j) * mask.width + i) * 4 + 3];
            data[(size_t(y) * w + x) * 4 + 3] = uint8_t(sum / (step * step));
        }
    return IconImage(w, h, std::move(data));
}

// The coloured version also needs its invisible margins removed, without losing its RGB.
IconImage TrimColor(const IconImage& source)
{
    int l = source.width, t = source.height, r = 0, b = 0;
    for (int y = 0; y < source.height; ++y)
        for (int x = 0; x < source.width; ++x) {
            if (source.Bytes()[(size_t(y) * source.width + x) * 4 + 3] < 64)
                continue;
            l = std::min(l, x);
            t = std::min(t, y);
            r = std::max(r, x + 1);
            b = std::max(b, y + 1);
        }
    if (l >= r || t >= b || (r - l == source.width && b - t == source.height))
        return source;
    const size_t stride = size_t(r - l) * 4;
    std::vector<uint8_t> pixels(stride * (b - t));
    for (int y = t; y < b; ++y)
        std::copy_n(source.Data() + (size_t(y) * source.width + l) * 4, stride, pixels.data() + (y - t) * stride);
    return IconImage(r - l, b - t, std::move(pixels));
}

// Only adapt single-tone artwork in colour mode. Even a small coloured status mark matters.
bool IsPlainGlyph(const IconImage& icon)
{
    bool light = true, dark = true;
    const auto& pixels = icon.Bytes();
    for (size_t i = 0; i + 3 < pixels.size(); i += 4) {
        const int a = pixels[i + 3];
        if (a < 64)
            continue;
        const int lo = std::min({pixels[i], pixels[i + 1], pixels[i + 2]});
        const int hi = std::max({pixels[i], pixels[i + 1], pixels[i + 2]});
        light &= lo * 5 >= a * 4;
        dark &= hi * 5 <= a;
        if ((!light && !dark) || (hi - lo) * 8 > a)
            return false;
    }
    return true;
}

std::wstring TrimTipText(std::wstring_view s)
{
    const size_t first = s.find_first_not_of(L" \t\r\n");
    if (first == std::wstring_view::npos)
        return {};
    const size_t last = s.find_last_not_of(L" \t\r\n");
    return std::wstring(s.substr(first, last - first + 1));
}

// SetWindowCompositionAttribute's accent (user32, no header): the acrylic blur behind the window.
struct AccentPolicy {
    int state;
    int flags;
    DWORD color; // AABBGGRR
    int animation;
};
struct CompositionData {
    DWORD attribute;
    PVOID data;
    SIZE_T size;
};
constexpr DWORD kAccentPolicy = 19;
constexpr int kAccentDisabled = 0, kAccentAcrylic = 4;

void SetAccent(HWND hwnd, int state, DWORD color)
{
    using Fn = BOOL(WINAPI*)(HWND, CompositionData*);
    static auto fn = reinterpret_cast<Fn>(GetProcAddress(GetModuleHandleW(L"user32.dll"), "SetWindowCompositionAttribute"));
    if (!fn)
        return;
    AccentPolicy accent{state, 2, color, 0};
    CompositionData data{kAccentPolicy, &accent, sizeof(accent)};
    fn(hwnd, &data);
}

} // namespace

// Light and dark: the system's acrylic, tinted as macOS's bar; transparent: nothing behind the ink, but
// an invisible piece of the bar's glass, through which its render thread measures what is behind it
// region by region (WM_GLASS_INK), as for the popups: the ink follows it.
void MenuBar::ApplyBackdrop()
{
    const MenuBarStyle look = Look();
    const bool transparent = look == MenuBarStyle::Transparent;
    surface_.SetGlassless(!transparent);
    if (transparent) {
        ShapeDip measure{D2D1::RectF(0, 0, float(rect_.right - rect_.left) / scale_, kHeight), 0};
        measure.fade = 1;
        surface_.SetShapes({measure});
    }
    switch (look) {
    case MenuBarStyle::Light:
    case MenuBarStyle::System: SetAccent(surface_.Hwnd(), kAccentAcrylic, 0x80F0F0F0); break;
    case MenuBarStyle::Dark: SetAccent(surface_.Hwnd(), kAccentAcrylic, 0x70201E1E); break;
    case MenuBarStyle::Transparent: SetAccent(surface_.Hwnd(), kAccentDisabled, 0); break;
    }
}

float MenuBar::TextWidth(const std::wstring& s, bool bold) const
{
    if (!dwrite_ || s.empty())
        return 0;
    return MeasureUiText(dwrite_.get(), s, kTextPx * scale_, bold ? DWRITE_FONT_WEIGHT_SEMI_BOLD : DWRITE_FONT_WEIGHT_NORMAL) / scale_;
}

std::wstring MenuBar::Clock() const
{
    SYSTEMTIME st{};
    GetLocalTime(&st);
    wchar_t date[64]{}, time[32]{};
    if (LanguageIsEnglish()) {
        GetDateFormatEx(L"en-US", 0, &st, L"ddd MMM d", date, int(std::size(date)), nullptr);
        // English words, but the user's own clock: 24-hour when their short time format is.
        wchar_t pattern[80]{};
        const bool hours24 =
            GetLocaleInfoEx(LOCALE_NAME_USER_DEFAULT, LOCALE_SSHORTTIME, pattern, int(std::size(pattern))) > 0 && wcschr(pattern, L'H') != nullptr;
        GetTimeFormatEx(L"en-US", TIME_NOSECONDS, &st, hours24 ? L"HH:mm" : nullptr, time, int(std::size(time)));
    } else {
        GetDateFormatEx(L"zh-CN", 0, &st, L"M月d日 ddd", date, int(std::size(date)), nullptr);
        GetTimeFormatEx(L"zh-CN", 0, &st, L"HH:mm", time, int(std::size(time)));
    }
    return std::wstring(date) + L"  " + time;
}

RECT MenuBar::EntryRect(const std::wstring& key) const
{
    for (const Item& it : items_)
        if (it.key == key)
            return RECT{rect_.left + LONG(std::lround(it.left * scale_)), rect_.top, rect_.left + LONG(std::lround(it.right * scale_)), rect_.bottom};
    return RECT{};
}

int MenuBar::ItemAt(POINT px) const
{
    const float x = float(px.x) / scale_, y = float(px.y) / scale_;
    if (y < 0 || y > kHeight)
        return -1;
    for (size_t i = 0; i < items_.size(); ++i)
        if (x >= items_[i].left && x < items_[i].right)
            return items_[i].key == L"#battery" ? -1 : int(i); // the charge is only shown
    return -1;
}

bool MenuBar::SyncAppSlots()
{
    std::vector<AppSlot> next;
    next.reserve(apps_.size());
    for (size_t i = 0; i < apps_.size(); ++i) {
        std::vector<std::shared_ptr<const TrayIcon>> icons;
        if (i < appIds_.size() && trayIconsFor)
            icons = trayIconsFor(appIds_[i].first, appIds_[i].second);
        else if (i < appIds_.size() && trayIconFor) {
            if (auto one = trayIconFor(appIds_[i].first, appIds_[i].second))
                icons.push_back(std::move(one));
        }
        if (icons.empty()) {
            next.push_back({i, nullptr});
        } else {
            for (auto& icon : icons)
                next.push_back({i, std::move(icon)});
        }
    }
    const bool changed = next.size() != appSlots_.size() || !std::equal(next.begin(), next.end(), appSlots_.begin(), [](const AppSlot& a, const AppSlot& b) {
                             return a.appIndex == b.appIndex && SameTraySlotBinding(a.tray.get(), b.tray.get());
                         });
    appSlots_ = std::move(next);
    for (size_t i = appSlots_.size(); i < slotBitmapCache_.size(); ++i)
        surface_.ForgetImage(SlotKey(i));
    slotBitmapCache_.resize(appSlots_.size());
    return changed;
}

std::shared_ptr<const TrayIcon> MenuBar::TrayForSlot(size_t slot) const { return slot < appSlots_.size() ? appSlots_[slot].tray : nullptr; }

void MenuBar::TrayChanged()
{
    if (apps_.empty())
        return;
    const bool slotsChanged = SyncAppSlots();
    if (!on_)
        return;
    if (slotsChanged) {
        hover_ = pressed_ = -1;
        HideHoverTip();
        Layout();
        if (onTrayHover)
            onTrayHover(nullptr, {});
    }
    UpdateHoverTip();
    surface_.Invalidate();
}

// The titles from the left, the entries from the right (DIP).
void MenuBar::Layout()
{
    const std::wstring hoverKey = (hover_ >= 0 && size_t(hover_) < items_.size()) ? items_[size_t(hover_)].key : std::wstring{};
    const std::wstring pressedKey = (pressed_ >= 0 && size_t(pressed_) < items_.size()) ? items_[size_t(pressed_)].key : std::wstring{};
    const std::wstring tipKey = (hoverTipItem_ >= 0 && size_t(hoverTipItem_) < items_.size()) ? items_[size_t(hoverTipItem_)].key : std::wstring{};

    items_.clear();
    const float w = float(rect_.right - rect_.left) / scale_;
    float x = kEdge;
    auto title = [&](const wchar_t* id, const std::wstring& text, bool bold) {
        if (!Shows(id))
            return;
        const float tw = std::ceil(TextWidth(text, bold)) + 2 * kTitlePad;
        items_.push_back({std::wstring(L"#") + id, x, x + tw});
        x += tw;
    };
    title(L"atrium", L"Atrium", true);
    title(L"settings", Tr(L"Settings"), false);
    title(L"files", Tr(L"Files"), false);
    // The entries from the right end leftwards: the reverse of kMenuBarItems' order, then the kept apps.
    float r = w - kEdge;
    auto entry = [&](const wchar_t* id, float width) {
        if (!Shows(id))
            return;
        items_.push_back({std::wstring(L"#") + id, r - width, r});
        r -= width;
    };
    entry(L"clock", std::ceil(TextWidth(clock_, false)) + 2 * kTitlePad);
    if (musicShown_)
        entry(L"nowplaying", kSlotW);
    entry(L"control", kSlotW);
    entry(L"spotlight", kSlotW);
    entry(L"network", kSlotW);
    if (status_.battery) // the charge, then the symbol
        entry(L"battery", kBatteryW + 5 + std::ceil(TextWidth(Percent(status_), false) * kPercentPx / kTextPx) + 2 * kTitlePad - 4);
    if (btPresent_)
        entry(L"bluetooth", kSlotW);
    if (weather_.ok)
        entry(L"weather", 18 + 4 + std::ceil(TextWidth(Degrees(weather_.temp), false)) + 2 * kTitlePad);
    if (!ime_.empty())
        entry(L"ime", std::max(kSlotW, std::ceil(TextWidth(ime_, false)) + 2 * kTitlePad));
    entry(L"tray", kSlotW);
    for (size_t i = appSlots_.size(); i-- > 0;) {
        items_.push_back({L"#app:" + std::to_wstring(i), r - kSlotW, r});
        r -= kSlotW;
    }

    auto findIndex = [&](const std::wstring& key) -> int {
        if (key.empty())
            return -1;
        for (size_t i = 0; i < items_.size(); ++i)
            if (items_[i].key == key)
                return int(i);
        return -1;
    };
    hover_ = findIndex(hoverKey);
    pressed_ = findIndex(pressedKey);
    hoverTipItem_ = findIndex(tipKey);
    if (hoverTipItem_ < 0 && tooltip_ && tooltip_->Visible())
        HideHoverTip();
}

namespace {
    // Compare premultiplied colours to the tile at the pixel's own opacity, avoiding a rim.
int TileDistance(const uint8_t* p, const uint8_t* bg)
{
    int d = 0;
    for (int k = 0; k < 3; ++k)
        d = std::max(d, std::abs(p[k] - (bg[k] * p[3] + 127) / 255));
    return d;
}

IconImage MakeMenuBarMask(const IconImage& image, bool separate, const uint8_t* tile, bool cutWhite)
{
    const int w = image.width, h = image.height;
    const auto pixel = [&](int x, int y) { return image.Data() + 4 * (size_t(y) * w + x); };
    int l = w, t = h, r = -1, b = -1;
    std::vector<uint8_t> alpha(size_t(w) * h);
    size_t visible = 0;
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            const auto* p = pixel(x, y);
            int a = p[3];
            if (separate && tile)
                a = std::clamp((TileDistance(p, tile) - 32) * 5 / 4, 0, a);
            else if (separate && cutWhite)
                a -= std::min({p[0], p[1], p[2]}) * 4 / 5;
            alpha[size_t(y) * w + x] = uint8_t(a);
            if (a < 64)
                continue;
            ++visible;
            l = std::min(l, x);
            r = std::max(r, x);
            t = std::min(t, y);
            b = std::max(b, y);
        }
        // Never discard a flat glyph or turn a faint interior highlight into the entire icon.
    if (!visible || (separate && visible * 16 < alpha.size()))
        return {};
    const int width = r - l + 1, height = b - t + 1;
    std::vector<uint8_t> out(size_t(width) * height * 4);
    for (int y = 0; y < height; ++y)
        for (int x = 0; x < width; ++x)
            out[(size_t(y) * width + x) * 4 + 3] = alpha[size_t(y + t) * w + x + l];
    return IconImage(width, height, std::move(out));
}
} // namespace

IconImage MenuBarMask(const IconImage& image)
{
    if (image.Empty())
        return {};
    const int w = image.width, h = image.height;
    const auto pixel = [&](int x, int y) { return image.Data() + 4 * (size_t(y) * w + x); };
    // Sample inside the straight edges, away from rounded corners and the mark in the middle.
    std::array<const uint8_t*, 12> edge{};
    size_t count = 0;
    const int dx = w / 16, dy = h / 16;
    for (int i = 1; i <= 3; ++i) {
        edge[count++] = pixel(w * i / 4, dy);
        edge[count++] = pixel(w * i / 4, h - 1 - dy);
        edge[count++] = pixel(dx, h * i / 4);
        edge[count++] = pixel(w - 1 - dx, h * i / 4);
    }
    const uint8_t* tile = nullptr;
    for (const auto* sample : edge) {
        if (sample[3] >= 250 && std::ranges::count_if(edge, [&](const auto* p) { return p[3] >= 232 && TileDistance(p, sample) < 40; }) >= 9) {
            tile = sample;
            break;
        }
    }

    // Keep coloured detail in transparent silhouettes too (e.g. a white belly on a dark bird).
    int light = 0, other = 0;
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            const auto* p = pixel(x, y);
            if (p[3] >= 192)
                (std::min({p[0], p[1], p[2]}) * 10 > 9 * p[3] ? light : other)++;
        }
    const bool cutWhite = !tile && light && other > light / 3;
    if (tile || cutWhite)
        if (auto mark = MakeMenuBarMask(image, true, tile, cutWhite); !mark.Empty())
            return mark;
    return MakeMenuBarMask(image, false, tile, cutWhite);
}

void MenuBar::Paint(Canvas& c)
{
    // Transparent: the glass's measure decides the ink, region by region (its theme's ink and wash, which
    // Canvas switches where what is behind needs the other). Light and dark: the look decides it.
    const MenuBarStyle look = Look();
    const bool adaptive = look == MenuBarStyle::Transparent && !c.panel;
    const bool light = look == MenuBarStyle::Light;
    if (!adaptive) {
        c.ink.dark.clear();
        c.theme = Theme::For(light);
        c.inkDark = light ? 1.f : 0.f;
    }
    c.halo = look == MenuBarStyle::Transparent;
    const D2D1_COLOR_F ink = adaptive ? c.theme.text : light ? Rgba(0x000000, 0.86f) : Rgba(0xFFFFFF, 0.94f);
    // The plate under the pointer (pressed: deeper): a light wash of the ink's opposite (white over light ink).
    D2D1_COLOR_F plate = adaptive ? c.theme.hover : light ? Rgba(0x000000, 0.14f) : Rgba(0xFFFFFF, 0.40f);
    if (adaptive)
        plate.a = std::min(1.f, plate.a * 2.f);
    if (musicShown_ && musicFeed_ && Shows(L"nowplaying")) { // the bars move while the music plays
        const double dt = musicMs_ > 0 ? c.now - musicMs_ : 0;
        musicMs_ = c.now;
        if (musicBars_.Step(musicFeed_->EffectivePeak(), musicFeed_->playing.load(std::memory_order_relaxed),
                            musicFeed_->intensity.load(std::memory_order_relaxed), dt))
            c.Continue();
        else
            musicMs_ = 0; // settled: the next frame starts afresh (WakeMusic)
    }
    const float w = float(rect_.right - rect_.left) / scale_;
    if (look != MenuBarStyle::Transparent) // a hairline under the bar, as macOS draws it
        c.Fill(D2D1::RectF(0, kHeight - 0.5f, w, kHeight), 0, light ? Rgba(0x000000, 0.08f) : Rgba(0x000000, 0.35f));
    for (size_t i = 0; i < items_.size(); ++i) {
        const Item& it = items_[i];
        const float hot = int(i) == pressed_ ? 1.f : int(i) == hover_ ? 0.6f : 0.f;
        if (hot > 0) { // grey under the pointer, deeper while pressed
            D2D1_COLOR_F p = plate;
            p.a *= hot;
            c.Fill(D2D1::RectF(it.left, kPlateInset, it.right, kHeight - kPlateInset), kPlateR, p);
        }
        PaintEntry(c, it, ink);
    }
}

// Cache the trimmed image until the source, appearance or pixel density changes.
float MenuBar::PrepareSlot(size_t slot)
{
    const auto& [app, tray] = appSlots_[slot];
    const bool live = tray && tray->image && !tray->image->Empty();
    const IconImage* source = app < appIcons_.size() ? &appIcons_[app] : nullptr;
    if (live)
        source = tray->image.get();
    auto& cache = slotBitmapCache_[slot];
    const uint64_t version = live ? tray->imageVersion : 0;
    if (cache.source.pixels == (source ? source->pixels : nullptr) && cache.version == version)
        return cache.width;
    surface_.ForgetImage(SlotKey(slot));
    cache = {};
    if (!source || source->Empty())
        return cache.width;
    cache.source = *source;
    cache.version = version;
    const bool useMask = monochrome_ || IsPlainGlyph(*source);
    const IconImage trimmed = useMask ? MenuBarMask(*source) : TrimColor(*source);
    if (!trimmed.Empty()) {
        const float fit = std::min(kAppPx / trimmed.height, 1.5f * kAppPx / trimmed.width);
        cache.width = trimmed.width * fit;
        cache.height = trimmed.height * fit;
        if (useMask)
            cache.mask = ReduceMask(trimmed, std::max(cache.width, cache.height) * scale_);
        else
            cache.color = trimmed;
    }
    return cache.width;
}

void MenuBar::PaintApp(Canvas& c, size_t slot, float cx, float mid, D2D1_COLOR_F ink)
{
    if (slot >= appSlots_.size())
        return;
    PrepareSlot(slot);
    const auto& tray = appSlots_[slot].tray;
    const auto& cache = slotBitmapCache_[slot];
    const float x = cache.width / 2, y = cache.height / 2;
    const auto rect = D2D1::RectF(cx - x, mid - y, cx + x, mid + y);
    if (!cache.mask.Empty())
        c.ImageMask(SlotKey(slot), cache.mask, rect, ink);
    else if (!cache.color.Empty())
        c.Image(SlotKey(slot), cache.color, rect);
    if (tray && trayAttention && trayAttention(*tray)) {
        const float pulse = 0.72f + 0.28f * float(std::sin(c.now * 0.006));
        c.Circle(cx + x, mid - y, 2.5f, D2D1::ColorF(0.96f, 0.22f, 0.25f, pulse));
        c.Continue();
    }
}

void MenuBar::PaintEntry(Canvas& c, const Item& it, D2D1_COLOR_F ink)
{
    const float mid = kHeight / 2, cx = (it.left + it.right) / 2;
    const D2D1_RECT_F all = D2D1::RectF(it.left, 0, it.right, kHeight), glyph = D2D1::RectF(cx - 9, mid - 9, cx + 9, mid + 9);
    D2D1_COLOR_F faint = ink;
    faint.a *= 0.45f;
    if (it.key.starts_with(L"#app:"))
        PaintApp(c, std::stoul(it.key.substr(5)), cx, mid, ink);
    else if (it.key == L"#atrium") // where macOS has its apple: the name, in bold
        c.Text(L"Atrium", all, kTextPx, ink, DWRITE_FONT_WEIGHT_SEMI_BOLD, 1);
    else if (it.key == L"#settings")
        c.Text(Tr(L"Settings"), all, kTextPx, ink, DWRITE_FONT_WEIGHT_NORMAL, 1);
    else if (it.key == L"#files")
        c.Text(Tr(L"Files"), all, kTextPx, ink, DWRITE_FONT_WEIGHT_NORMAL, 1);
    else if (it.key == L"#clock")
        c.Text(clock_, all, kTextPx, ink, DWRITE_FONT_WEIGHT_NORMAL, 1);
    else if (it.key == L"#ime")
        c.ImeGlyph(ime_, all, kTextPx, ink, DWRITE_FONT_WEIGHT_MEDIUM);
    else if (it.key == L"#bluetooth")
        c.Glyph(L"\uE702", glyph, kGlyphPx, btOn_ ? ink : faint);
    else if (it.key == L"#weather") {
        const float l = it.left + kTitlePad;
        PaintWeatherSymbol(c, weather_.code, weather_.day, l + 9, mid, 16, ink);
        c.Text(Degrees(weather_.temp), D2D1::RectF(l + 22, 0, it.right, kHeight), kTextPx, ink);
    } else if (it.key == L"#network") {
        if (status_.airplane)
            c.Glyph(L"\uE709", glyph, kGlyphPx, ink);
        else if (status_.connected && !status_.wifi)
            c.Glyph(L"\uE839", glyph, kGlyphPx, ink);
        else
            c.WifiFan(cx, mid, kFanR, status_.connected ? WifiSteps(status_.signal) : 0, ink);
    } else if (it.key == L"#battery") {
        // As macOS with its percentage shown: "68%", then the symbol.
        const float right = it.right - kTitlePad + 2;
        c.Battery(D2D1::RectF(right - kBatteryW, mid - kBatteryW / 4, right, mid + kBatteryW / 4), status_.batteryPercent, status_.charging, ink);
        c.Text(Percent(status_), D2D1::RectF(it.left, 0, right - kBatteryW - 5, kHeight), kPercentPx, ink, DWRITE_FONT_WEIGHT_MEDIUM, 2);
    } else if (it.key == L"#tray") { // the bar's tray entry, pointing down to its panel
        c.Glyph(L"\uE70D", glyph, kGlyphPx - 2, ink);
    } else if (it.key == L"#nowplaying") { // the bar's five bars (BarExtrasPainter::DrawMusic), in the menu bar's ink
        const float side = 16, bar = side * 0.11f, gap = side * 0.0925f;
        float x = cx - (float(MusicBars::kCount) * bar + float(MusicBars::kCount - 1) * gap) / 2;
        for (size_t i = 0; i < MusicBars::kCount; ++i, x += bar + gap) {
            const float h = std::max(bar, side * musicBars_.Height(i));
            c.Fill(D2D1::RectF(x, mid - h / 2, x + bar, mid + h / 2), bar / 2, ink);
        }
    } else if (it.key == L"#spotlight") { // a magnifier, as macOS's
        c.Glyph(L"\uE721", glyph, kGlyphPx - 1, ink);
    } else if (it.key == L"#control") { // the control centre's two switches: light outlines, as macOS's
        const float l = cx - 7, r = cx + 7;
        c.Stroke(D2D1::RectF(l, mid - 5.6f, r, mid - 0.9f), 2.35f, ink, 1.1f);
        c.Stroke(D2D1::RectF(l, mid + 0.9f, r, mid + 5.6f), 2.35f, ink, 1.1f);
        c.Circle(l + 2.35f, mid - 3.25f, 1.5f, ink);
        c.Circle(r - 2.35f, mid + 3.25f, 1.5f, ink);
    }
}

std::wstring MenuBar::HoverTipTextFor(size_t itemIndex) const
{
    if (itemIndex < items_.size() && items_[itemIndex].key == L"#nowplaying")
        return TrimTipText(musicTip_); // the track, as on the bar
    if (itemIndex >= items_.size() || !items_[itemIndex].key.starts_with(L"#app:"))
        return {};
    const size_t slot = std::stoul(items_[itemIndex].key.substr(5));
    if (const auto tray = TrayForSlot(slot)) {
        if (const std::wstring tip = TrimTipText(tray->tip); !tip.empty())
            return tip;
    }
    const size_t appIdx = slot < appSlots_.size() ? appSlots_[slot].appIndex : slot;
    return appIdx < apps_.size() ? TrimTipText(apps_[appIdx].name) : std::wstring{};
}

void MenuBar::ArmHoverTip()
{
    KillTimer(surface_.Hwnd(), kTipTimer);
    if (!on_ || !shown_ || hover_ < 0 || HoverTipTextFor(size_t(hover_)).empty()) {
        HideHoverTip();
        return;
    }
    if (tooltip_ && tooltip_->Visible()) {
        ShowHoverTip();
        return;
    }
    SetTimer(surface_.Hwnd(), kTipTimer, kTipDelayMs, nullptr);
}

void MenuBar::ShowHoverTip()
{
    if (!tooltip_ || !on_ || !shown_ || hover_ < 0 || size_t(hover_) >= items_.size()) {
        HideHoverTip();
        return;
    }
    const std::wstring text = HoverTipTextFor(size_t(hover_));
    if (text.empty()) {
        HideHoverTip();
        return;
    }
    hoverTipText_ = text;
    hoverTipItem_ = hover_;
    const float wDip =
        dwrite_ ?
            std::clamp(std::ceil(MeasureUiText(dwrite_.get(), text, kTipFontPx * scale_, DWRITE_FONT_WEIGHT_NORMAL) / scale_) + 2 * kTipPadX, 40.f, 340.f) :
            120.f;
    const float hDip = std::max(kTipMinH, std::ceil(kTipFontPx * 1.4f) + 2 * kTipPadY);
    hoverTipSize_ = D2D1::SizeF(wDip, hDip);
    const RECT anchor = EntryRect(items_[size_t(hover_)].key);
    const int tipW = std::max(1, int(std::lround(wDip * scale_)));
    const int tipH = std::max(1, int(std::lround(hDip * scale_)));
    const int cx = (anchor.left + anchor.right) / 2;
    const int gap = std::max(4, int(std::lround(4 * scale_)));
    const int left = std::clamp(cx - tipW / 2, int(rect_.left + 4), std::max(int(rect_.left + 4), int(rect_.right - tipW - 4)));
    const int top = rect_.bottom + gap;
    tooltip_->Show(RECT{left, top, left + tipW, top + tipH}, false, POINT{cx, anchor.bottom}, false, true);
    tooltip_->Invalidate();
}

void MenuBar::HideHoverTip()
{
    KillTimer(surface_.Hwnd(), kTipTimer);
    hoverTipItem_ = -1;
    hoverTipText_.clear();
    if (tooltip_ && tooltip_->Visible())
        tooltip_->Hide(false);
}

void MenuBar::UpdateHoverTip()
{
    if (hoverTipItem_ < 0 || !tooltip_ || !tooltip_->Visible())
        return;
    if (hover_ < 0 || HoverTipTextFor(size_t(hover_)).empty()) {
        HideHoverTip();
        return;
    }
    ShowHoverTip();
}

void MenuBar::SetStatus(const SystemStatus& status)
{
    if (status == status_)
        return;
    status_ = status;
    if (on_) {
        Layout();
        surface_.Invalidate();
    }
}

void MenuBar::SetIme(const std::wstring& glyph)
{
    if (glyph == ime_)
        return;
    ime_ = glyph;
    if (on_) {
        Layout();
        surface_.Invalidate();
    }
}

void MenuBar::SetMusic(std::shared_ptr<MusicFeed> feed, bool shown, std::wstring tip)
{
    const bool relayout = shown != musicShown_;
    musicFeed_ = std::move(feed);
    musicShown_ = shown;
    musicTip_ = std::move(tip);
    if (!on_)
        return;
    if (relayout)
        Layout();
    UpdateHoverTip();
    surface_.Invalidate();
}

void MenuBar::WakeMusic()
{
    if (on_ && musicShown_ && Shows(L"nowplaying"))
        surface_.Invalidate();
}

bool MenuBar::Shows(const wchar_t* id) const { return std::ranges::find(shownItems_, id) != shownItems_.end(); }

void MenuBar::SetWeather(const Weather& weather)
{
    weather_ = weather;
    if (on_) {
        Layout();
        surface_.Invalidate();
    }
}

void MenuBar::SetRadio(bool btPresent, bool btOn)
{
    if (btPresent_ == btPresent && btOn_ == btOn)
        return;
    btPresent_ = btPresent;
    btOn_ = btOn;
    if (on_) {
        Layout();
        surface_.Invalidate();
    }
}

// A right-hand entry: its panel opens below it.
void MenuBar::Press(int index)
{
    if (index < 0 || size_t(index) >= items_.size())
        return;
    const std::wstring key = items_[size_t(index)].key;
    const RECT anchor = EntryRect(key);
    if (key.starts_with(L"#app:")) { // its tray icon's click when it has one, as in the tray; else the app
        const size_t slot = std::stoul(key.substr(5));
        if (const auto tray = TrayForSlot(slot); tray && onTrayClick) {
            onTrayClick(*tray, anchor, false);
            return;
        }
        const size_t appIdx = slot < appSlots_.size() ? appSlots_[slot].appIndex : slot;
        if (appIdx < apps_.size() && onApp)
            onApp(apps_[appIdx]);
    } else if (key == L"#atrium" && onAtrium)
        onAtrium();
    else if (key == L"#settings" && onSettings)
        onSettings();
    else if (key == L"#files" && onFiles)
        onFiles();
    else if (key == L"#clock" && onClock)
        onClock(anchor, rect_);
    else if (key == L"#network" && onWifi)
        onWifi(anchor, rect_);
    else if (key == L"#bluetooth" && onBluetooth)
        onBluetooth(anchor, rect_);
    else if (key == L"#control" && onControl)
        onControl(anchor, rect_);
    else if (key == L"#tray" && onTray)
        onTray(anchor, rect_);
    else if (key == L"#nowplaying" && onNowPlaying)
        onNowPlaying(anchor, rect_);
    else if (key == L"#spotlight" && onSpotlight)
        onSpotlight();
    else if (key == L"#weather" && onWeather)
        onWeather(anchor, rect_);
    else if (key == L"#ime" && onIme)
        onIme();
}

} // namespace atrium
