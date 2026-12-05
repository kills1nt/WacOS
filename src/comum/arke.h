#pragma once
// Arke look (github.com/Koimsurai/Arke, crates/ui/src/theme.rs): the design the whole shell follows since
// 12/2026, when Arke became the file manager. Same two layers as Arke: a raw palette per theme (ground,
// surface, overlay, ink, signal) and semantic colors that are ink at an opacity. Theme, dark shade and accent
// are read from Arke's own settings (%APPDATA%\Arke\settings.json), so the shell always matches the file
// manager; without Arke installed it follows Windows (light/dark) and Arke orange.
// Header only: the shell, the menus (context_menu.obj), Settings and the apps include it.
#include <windows.h>
#include <d2d1.h>
#include <string>
#include <cmath>
#include <algorithm>
#include <cstdio>
#include <cstdint>
#include <cwchar>

namespace arke {

struct Palette {
    uint32_t ground, surface, overlay, ink, signal, danger, onSignal, veil;
    float muted, subtle, disabled, line, lineStrong, wash, washStrong, signalWash, selection;
};
// Arke's LIGHT / DARK / GRAY palettes (selection = the neutral wash of the sidebar's current row)
inline constexpr Palette LIGHT{ 0xf3f3f3, 0xfbfbfb, 0xffffff, 0x1b1b1b, 0xc2410c, 0xc4314b, 0xffffff, 0x141414,
                                0.78f, 0.63f, 0.36f, 0.10f, 0.22f, 0.045f, 0.08f, 0.12f, 0.10f };
inline constexpr Palette DARK{ 0x101012, 0x18191b, 0x222326, 0xcdd0d5, 0xfb923c, 0xf07a8c, 0x1a0f0a, 0x000000,
                               0.77f, 0.58f, 0.34f, 0.08f, 0.16f, 0.045f, 0.08f, 0.10f, 0.11f };
inline constexpr Palette GRAY{ 0x1c1c1c, 0x272727, 0x353535, 0xf3f3f3, 0xfb923c, 0xf07a8c, 0x1a0f0a, 0x000000,
                               0.70f, 0.52f, 0.32f, 0.09f, 0.20f, 0.05f, 0.09f, 0.15f, 0.13f };

inline D2D1_COLOR_F Hex(uint32_t v, float a = 1) {
    return D2D1::ColorF(((v >> 16) & 0xff) / 255.f, ((v >> 8) & 0xff) / 255.f, (v & 0xff) / 255.f, a);
}
inline D2D1_COLOR_F Alpha(D2D1_COLOR_F c, float a) { c.a = a; return c; }
inline D2D1_COLOR_F Mix(D2D1_COLOR_F a, D2D1_COLOR_F b, float t) {
    return D2D1::ColorF(a.r + (b.r - a.r) * t, a.g + (b.g - a.g) * t, a.b + (b.b - a.b) * t, 1);
}

// ---- OKLCH (Arke's accent_for: keep hue and chroma, move lightness until it reads on paper and frame)
namespace detail {
inline float Lin(float v) { return v <= 0.04045f ? v / 12.92f : std::pow((v + 0.055f) / 1.055f, 2.4f); }
inline float Lum(D2D1_COLOR_F c) {
    auto l = [](float v) { return v <= 0.03928f ? v / 12.92f : std::pow((v + 0.055f) / 1.055f, 2.4f); };
    return 0.2126f * l(c.r) + 0.7152f * l(c.g) + 0.0722f * l(c.b);
}
inline float Contrast(D2D1_COLOR_F fg, D2D1_COLOR_F bg) {
    float a = Lum(fg), b = Lum(bg);
    return ((a > b ? a : b) + 0.05f) / ((a < b ? a : b) + 0.05f);
}
inline void ToOklch(D2D1_COLOR_F c, float& L, float& C, float& H) {
    float r = Lin(c.r), g = Lin(c.g), b = Lin(c.b);
    float l_ = std::cbrt(0.41222146f * r + 0.53633255f * g + 0.051445995f * b);
    float m_ = std::cbrt(0.2119035f * r + 0.6806995f * g + 0.10739696f * b);
    float s_ = std::cbrt(0.08830246f * r + 0.28171885f * g + 0.6299787f * b);
    L = 0.21045426f * l_ + 0.7936178f * m_ - 0.004072047f * s_;
    float A = 1.9779985f * l_ - 2.4285922f * m_ + 0.4505937f * s_;
    float B = 0.025904037f * l_ + 0.78277177f * m_ - 0.80867577f * s_;
    C = std::hypot(A, B);
    H = std::atan2(B, A) * 57.29578f; if (H < 0) H += 360;
}
inline void OklchLinear(float L, float C, float H, float out[3]) {
    float hr = H / 57.29578f, a = C * std::cos(hr), b = C * std::sin(hr);
    float l_ = L + 0.39633778f * a + 0.21580376f * b, m_ = L - 0.105561346f * a - 0.06385417f * b, s_ = L - 0.08948418f * a - 1.2914855f * b;
    float l3 = l_ * l_ * l_, m3 = m_ * m_ * m_, s3 = s_ * s_ * s_;
    out[0] = 4.0767417f * l3 - 3.3077116f * m3 + 0.23096994f * s3;
    out[1] = -1.268438f * l3 + 2.6097574f * m3 - 0.34131938f * s3;
    out[2] = -0.0041960863f * l3 - 0.7034186f * m3 + 1.7076147f * s3;
}
inline D2D1_COLOR_F Oklch(float L, float C, float H) {
    float lin[3]; OklchLinear(L, C, H, lin);
    auto g = [](float x) { x = x < 0 ? 0 : x > 1 ? 1 : x; return x <= 0.0031308f ? 12.92f * x : 1.055f * std::pow(x, 1 / 2.4f) - 0.055f; };
    return D2D1::ColorF(g(lin[0]), g(lin[1]), g(lin[2]), 1);
}
inline D2D1_COLOR_F InGamut(float L, float C, float H) {
    for (int i = 0; i < 40; i++) {
        float lin[3]; OklchLinear(L, C, H, lin);
        bool ok = true; for (float v : lin) if (v < -0.0005f || v > 1.0005f) ok = false;
        if (ok) break;
        C *= 0.92f;
    }
    return Oklch(L, C, H);
}
// the user's color as this theme's signal, plus the text color on it
inline void AccentFor(D2D1_COLOR_F color, const Palette& p, D2D1_COLOR_F& signal, D2D1_COLOR_F& on) {
    float L, C, H; ToOklch(color, L, C, H);
    D2D1_COLOR_F surface = Hex(p.surface), ground = Hex(p.ground);
    bool darkTheme = Lum(surface) < 0.2f;
    auto clear = [&](D2D1_COLOR_F c) { return Contrast(c, surface) >= 4.5f && Contrast(c, ground) >= 4.5f; };
    signal = color; signal.a = 1;
    bool tooBright = darkTheme && L > 0.75f;
    if (tooBright || !clear(signal)) {
        float l = tooBright ? 0.75f : (L < 0.06f ? 0.06f : L > 0.97f ? 0.97f : L), step = darkTheme ? 0.005f : -0.005f;
        for (;;) {
            signal = InGamut(l, C, H);
            if (clear(signal) || l < 0.05f || l > 0.98f) break;
            l += step;
        }
    }
    D2D1_COLOR_F white = D2D1::ColorF(1, 1, 1, 1), deep = InGamut(0.17f, 0.02f, H);
    on = Contrast(white, signal) >= Contrast(deep, signal) ? white : deep;
}
// how strongly the signal washes a selected row so it stands out as much as Arke orange does
inline float WashStrength(D2D1_COLOR_F signal, const Palette& p) {
    D2D1_COLOR_F s = Hex(p.surface);
    float target = Contrast(Mix(s, Hex(p.signal), p.signalWash), s);
    float lo = p.signalWash * 0.5f, hi = p.signalWash * 2;
    for (int i = 0; i < 16; i++) { float mid = (lo + hi) / 2; if (Contrast(Mix(s, signal, mid), s) < target) lo = mid; else hi = mid; }
    return hi;
}
inline bool ParseHex(const std::string& s, uint32_t& v) {
    if (s.size() != 7 || s[0] != '#') return false;
    char* end = nullptr; v = (uint32_t)strtoul(s.c_str() + 1, &end, 16);
    return end && !*end;
}
inline std::string JsonStr(const std::string& j, const char* key) {  // "key": "value" (flat, enough for settings.json)
    std::string k = std::string("\"") + key + "\"";
    size_t i = j.find(k); if (i == std::string::npos) return "";
    i = j.find(':', i + k.size()); if (i == std::string::npos) return "";
    i = j.find_first_not_of(" \t\r\n", i + 1); if (i == std::string::npos || j[i] != '"') return "";
    size_t e = j.find('"', i + 1); return e == std::string::npos ? "" : j.substr(i + 1, e - i - 1);
}
inline bool WindowsDark() {
    DWORD v = 1, n = sizeof(v);
    RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize", L"AppsUseLightTheme", RRF_RT_REG_DWORD, nullptr, &v, &n);
    return v == 0;
}
inline bool WindowsAccent(uint32_t& rgb) {
    DWORD v = 0, n = sizeof(v);  // AccentColor is ABGR
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\DWM", L"AccentColor", RRF_RT_REG_DWORD, nullptr, &v, &n) != ERROR_SUCCESS) return false;
    rgb = ((v & 0xff) << 16) | (v & 0xff00) | ((v >> 16) & 0xff);
    return true;
}
}  // namespace detail

// Resolved colors of the current look (D2D, straight alpha)
struct Look {
    bool dark = true, gray = false;
    D2D1_COLOR_F ground, surface, overlay, ink;          // frame, paper, floating layers, text
    D2D1_COLOR_F muted, subtle, disabled;                // secondary texts
    D2D1_COLOR_F line, lineStrong, wash, washStrong;     // hairlines, hover, pressed
    D2D1_COLOR_F selection;                              // current item in navigation (neutral)
    D2D1_COLOR_F signal, signalWash, onSignal, signalLine;  // accent, its row wash, text on it, its edge
    D2D1_COLOR_F danger, card, veil;                     // destructive, a card on the paper, a scrim's color
};

inline Look Build(bool dark, bool gray, bool hasAccent, uint32_t accent) {
    const Palette& p = !dark ? LIGHT : gray ? GRAY : DARK;
    Look k; k.dark = dark; k.gray = gray;
    k.ground = Hex(p.ground); k.surface = Hex(p.surface); k.overlay = Hex(p.overlay); k.ink = Hex(p.ink);
    k.muted = Hex(p.ink, p.muted); k.subtle = Hex(p.ink, p.subtle); k.disabled = Hex(p.ink, p.disabled);
    k.line = Hex(p.ink, p.line); k.lineStrong = Hex(p.ink, p.lineStrong);
    k.wash = Hex(p.ink, p.wash); k.washStrong = Hex(p.ink, p.washStrong);
    k.selection = Hex(p.ink, p.selection);
    float washA = p.signalWash;
    if (hasAccent) { detail::AccentFor(Hex(accent), p, k.signal, k.onSignal); washA = detail::WashStrength(k.signal, p); }
    else { k.signal = Hex(p.signal); k.onSignal = Hex(p.onSignal); }
    k.signalWash = Alpha(k.signal, washA); k.signalLine = Alpha(k.signal, 0.55f);
    k.danger = Hex(p.danger);
    k.card = dark ? D2D1::ColorF(1, 1, 1, 0.045f) : D2D1::ColorF(1, 1, 1, 0.8f);
    k.veil = Hex(p.veil);
    return k;
}

// The current look: Arke's settings, re-read when the file changes (checked at most twice a second).
// forceDark: -1 = Arke's theme, 0/1 = this one (the shell's own "tema" when the user set one).
inline const Look& Get(int forceDark = -1) {
    static Look cache; static bool have = false; static DWORD checked = 0; static FILETIME stamp{}; static int lastForce = -2;
    static std::string theme, shade; static bool hasAccent = false, accentWindows = false; static uint32_t accent = 0;
    DWORD now = GetTickCount();
    if (have && forceDark == lastForce && now - checked < 500) return cache;
    checked = now;
    wchar_t path[MAX_PATH]; DWORD n = GetEnvironmentVariableW(L"APPDATA", path, MAX_PATH);
    std::wstring file = n ? std::wstring(path) + L"\\Arke\\settings.json" : L"";
    WIN32_FILE_ATTRIBUTE_DATA fa{};
    bool exists = !file.empty() && GetFileAttributesExW(file.c_str(), GetFileExInfoStandard, &fa);
    bool changed = !have || forceDark != lastForce || (exists && CompareFileTime(&fa.ftLastWriteTime, &stamp) != 0);
    if (exists && CompareFileTime(&fa.ftLastWriteTime, &stamp) != 0) {
        stamp = fa.ftLastWriteTime;
        FILE* f = nullptr; std::string j;
        if (!_wfopen_s(&f, file.c_str(), L"rb") && f) { char buf[8192]; size_t r; while ((r = fread(buf, 1, sizeof(buf), f)) > 0) j.append(buf, r); fclose(f); }
        theme = detail::JsonStr(j, "theme"); shade = detail::JsonStr(j, "dark_shade");
        std::string a = detail::JsonStr(j, "accent");
        accentWindows = a == "windows" || a == "system";
        hasAccent = detail::ParseHex(a, accent);
    }
    // the system's light/dark can change while Arke's file doesn't
    bool dark = forceDark >= 0 ? forceDark == 1 : theme == "light" ? false : theme == "dark" ? true : detail::WindowsDark();
    uint32_t acc = accent; bool useAcc = hasAccent;
    if (accentWindows) useAcc = detail::WindowsAccent(acc);
    static bool lastDark = !dark; static uint32_t lastAcc = 0xffffffff;
    if (changed || dark != lastDark || (useAcc ? acc : 0xfffffffe) != lastAcc) {
        cache = Build(dark, shade == "gray", useAcc, acc);
        lastDark = dark; lastAcc = useAcc ? acc : 0xfffffffe;
    }
    have = true; lastForce = forceDark;
    return cache;
}

// A macOS color (as the WacOS apps were written) turned into this look's: system blue and the Music red become the
// accent, neutral grays move onto Arke's ramp, translucent white/black become ink with the same alpha, real colors stay.
inline D2D1_COLOR_F FromMac(const Look& k, D2D1_COLOR_F c) {
    auto is = [&](int r, int g, int b) { return std::fabs(c.r * 255 - r) < 4 && std::fabs(c.g * 255 - g) < 4 && std::fabs(c.b * 255 - b) < 4; };
    // macOS system blue (the apps' accent) and the Music app's red: Arke's accent
    if (is(10, 132, 255) || is(0, 122, 255) || is(0, 136, 255) || is(0, 100, 224) || is(250, 45, 85) || is(250, 45, 72) || is(252, 60, 68) || is(255, 45, 85)) return Alpha(k.signal, c.a);
    float hi = std::max({ c.r, c.g, c.b }), lo = std::min({ c.r, c.g, c.b });
    if (hi - lo > 0.07f) return c;  // real colors (calendars, weather, photos, charts) stay
    float v = (c.r + c.g + c.b) / 3;
    if (c.a < 0.999f) {  // translucent neutrals: white over dark / black over light = washes, hairlines, secondary text
        if (k.dark == (v > 0.5f)) return Alpha(k.ink, c.a);
        return c;  // shadows
    }
    // opaque neutrals: the macOS gray ramp onto Arke's (ground < surface < overlay ... ink)
    auto mix = [](D2D1_COLOR_F a, D2D1_COLOR_F b, float t) { return Mix(a, b, std::clamp(t, 0.f, 1.f)); };
    float g = v * 255;
    if (k.dark) {
        if (g <= 8) return c;  // black (video, photo letterbox)
        if (g <= 30) return mix(k.ground, k.surface, (g - 8) / 22);
        if (g <= 58) return mix(k.surface, k.overlay, (g - 30) / 28);
        return mix(k.overlay, k.ink, (g - 58) / 197);
    }
    if (g >= 250) return k.surface;
    if (g >= 236) return mix(k.ground, k.surface, (g - 236) / 14);
    return mix(k.ink, k.ground, g / 236);
}

// Type and sizes (Arke: Segoe UI Variable Text 14 body, 12 details, 15/20/24 semibold titles; radii 4/8/12)
inline const wchar_t* Font() { return L"Segoe UI Variable Text"; }
inline const wchar_t* FontDisplay() { return L"Segoe UI Variable Display"; }
inline const wchar_t* Icons() { return L"Segoe Fluent Icons"; }  // thin line glyphs, the closest to Arke's icon set
constexpr float R4 = 4, R8 = 8, R12 = 12;   // small controls / rows, buttons, cards / floating surfaces
constexpr float ROW = 32, ROW_MENU = 30, CTL = 32, BAR = 48, MENU_INSET = 4;

}  // namespace arke
