// Widgets da mesa, como no macOS Sequoia: Relógio Mundial, Tempo, Relógio, Calendário e Nascer do Sol.
// Ficam logo acima da área de trabalho (abaixo de todas as janelas), arrastáveis; posições em ajustes.txt.
// Medidas da referência (Sequoia, 0,72 px por pt): pequeno 170 × 170 pt, médio 364 × 170 pt, 16 pt entre
// eles, canto de 21 pt. Claro: as cores de cada widget (Tempo em degradê do céu, Calendário branco, Relógio
// Mundial preto, Relógio em vidro). Escuro: todos em vidro desfocado da mesa, com texto e símbolos brancos.
// O tempo vem do Open-Meteo (sem chave), a cada 15 min, para a cidade em ajustes.txt (padrão: a do fuso do Windows, comum/cidade_padrao.h);
// a última resposta fica em %APPDATA%\Shell\tempo.json para aparecer já ao ligar.
#include "shell.h"
#include "../comum/temperatura.h"
#include "../comum/fonte_cjk.h" // a reserva para coreano, japonês e chinês
#include "../comum/cidade_padrao.h"
#include "../menu/context_menu.h"
#include <dwmapi.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shlwapi.h>
#include <tuple>
#include <winhttp.h>
#include <algorithm>
#include <cmath>
#include <ctime>
#include <map>
#include <mutex>
#include <thread>
#include <atomic>
#include "../comum/idioma.h"
#pragma comment(lib, "winhttp.lib")

namespace {

const float SMALL = 170, MEDIUM = 356, GAP = 16, RADIUS_SEQ = 21, MARGIN = 16;
inline float WidgetRadius() { return ui::ArkeUI() ? 12.f : liquid::On() ? 26.f : RADIUS_SEQ; }  // Arke: floating surface 12  // Tahoe: mais redondos
const UINT WM_WX_READY = WM_APP + 60, WM_DM_READY = WM_APP + 63;  // 61, 62: frame and desk below
const float PI = 3.14159265f;

enum Kind { K_WORLD, K_WEATHER, K_CLOCK, K_CALENDAR, K_SUN, K_MEDIA, K_POWER, K_DOWN, K_GART };
struct Widget {
    Kind kind; const wchar_t* id; const wchar_t* name; float w, h;
    HWND wnd = nullptr, back = nullptr;
    bool glass = false, on = true;
    int rc = -1, row = -1;  // casa na grade (rc: coluna da borda direita, contando da direita)
    ui::GpuSurface s;
};
std::vector<Widget> g_w;
HWND g_menuOwner;        // dono invisível do menu de contexto (o menu precisa de um dono em primeiro plano)
HWND g_ghost;            // sombra da casa de destino ao arrastar
HWND g_timer;            // janela que recebe os relógios e a chegada do tempo
bool g_dark, g_placing;
int g_lastMinute = -1;

// arrastar
Widget* g_drag; POINT g_dragStart, g_winStart; bool g_dragging;
Widget* g_gripHot; Widget* g_resize;  // the resize corner under the pointer / being dragged

// ---------------------------------------------------------------- tempo (Open-Meteo)
struct Hour { double t; float temp; int code; bool day; };
struct Weather {
    bool ok = false;
    float temp = 0; int code = 0; bool day = true;
    float hi = 0, lo = 0;
    double sunrise[2]{}, sunset[2]{};
    int utcOffset = -3 * 3600;
    std::vector<Hour> hours;
};
std::mutex g_mx;
Weather g_wx;
std::atomic<bool> g_fetching{ false };

std::wstring City() { static cidade::Padrao def; return shell::Setting(L"tempoCidade", def.nome.c_str()); }  // sem cidade: a do fuso do Windows
}  // namespace

// Para a Siri (issue #38: ela não sabia nada do PC): a condição do código WMO do Open-Meteo, em inglês (o modelo responde
// no idioma da pergunta)
// a temperatura na unidade escolhida (Ajustes > Barra de menus > Temperatura; issues #247 e #264)
static bool UnidadeF() { return temperatura::Fahrenheit(shell::Setting(L"temperatura", L"auto")); }
static float TF(float c) { return temperatura::Mostra(c, UnidadeF()); }

std::wstring widgets::ResumoTempo() {
    Weather w;
    { std::lock_guard<std::mutex> lk(g_mx); w = g_wx; }
    if (!w.ok) return L"";
    int c = w.code;
    const wchar_t* cond = c == 0 ? L"clear sky" : c <= 2 ? L"partly cloudy" : c == 3 ? L"overcast" : c <= 48 ? L"fog"
                        : c <= 57 ? L"drizzle" : c <= 67 ? L"rain" : c <= 77 ? L"snow" : c <= 82 ? L"rain showers"
                        : c <= 86 ? L"snow showers" : L"thunderstorm";
    wchar_t b[300];
    const wchar_t* u = UnidadeF() ? L"°F" : L"°C";
    swprintf_s(b, L"Weather now in %ls: %.0f%ls, %ls; today's high %.0f%ls, low %.0f%ls.", City().c_str(), TF(w.temp), u, cond, TF(w.hi), u, TF(w.lo), u);
    return b;
}

namespace {

std::string Section(const std::string& j, const char* key) {
    size_t p = j.find(std::string("\"") + key + "\":{");
    if (p == std::string::npos) return "";
    p = j.find('{', p);
    int depth = 0;
    for (size_t i = p; i < j.size(); i++) {
        if (j[i] == '{') depth++;
        else if (j[i] == '}' && --depth == 0) return j.substr(p, i - p + 1);
    }
    return "";
}
double Number(const std::string& s, const char* key) {
    size_t p = s.find(std::string("\"") + key + "\":");
    if (p == std::string::npos) return NAN;
    p += strlen(key) + 3;
    while (p < s.size() && s[p] == ' ') p++;
    if (s.compare(p, 4, "null") == 0) return NAN;
    return strtod(s.c_str() + p, nullptr);
}
std::vector<double> Array(const std::string& s, const char* key) {
    std::vector<double> v;
    size_t p = s.find(std::string("\"") + key + "\":[");
    if (p == std::string::npos) return v;
    p = s.find('[', p) + 1;
    while (p < s.size() && s[p] != ']') {
        while (p < s.size() && (s[p] == ' ' || s[p] == ',')) p++;
        if (s[p] == ']') break;
        if (s.compare(p, 4, "null") == 0) { v.push_back(NAN); p += 4; continue; }
        char* e = nullptr;
        v.push_back(strtod(s.c_str() + p, &e));
        if (e == s.c_str() + p) break;
        p = e - s.c_str();
    }
    return v;
}

bool Parse(const std::string& j, Weather& w) {
    std::string cur = Section(j, "current"), hr = Section(j, "hourly"), dl = Section(j, "daily");
    if (cur.empty() || hr.empty() || dl.empty()) return false;
    double off = Number(j, "utc_offset_seconds");
    if (!std::isnan(off)) w.utcOffset = (int)off;
    w.temp = (float)Number(cur, "temperature_2m");
    w.code = (int)Number(cur, "weather_code");
    w.day = Number(cur, "is_day") > 0.5;
    auto t = Array(hr, "time"), tp = Array(hr, "temperature_2m"), c = Array(hr, "weather_code"), d = Array(hr, "is_day");
    w.hours.clear();
    for (size_t i = 0; i < t.size() && i < tp.size() && i < c.size() && i < d.size(); i++)
        w.hours.push_back({ t[i], (float)tp[i], (int)c[i], d[i] > 0.5 });
    auto mx = Array(dl, "temperature_2m_max"), mn = Array(dl, "temperature_2m_min"), sr = Array(dl, "sunrise"), ss = Array(dl, "sunset");
    if (mx.empty() || mn.empty() || sr.size() < 2 || ss.size() < 2 || std::isnan(w.temp)) return false;
    w.hi = (float)mx[0]; w.lo = (float)mn[0];
    for (int i = 0; i < 2; i++) { w.sunrise[i] = sr[i]; w.sunset[i] = ss[i]; }
    w.ok = true;
    return true;
}

std::wstring CachePath() {
    PWSTR p = nullptr; std::wstring f;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_RoamingAppData, 0, nullptr, &p))) { f = std::wstring(p) + L"\\Shell\\tempo.json"; CoTaskMemFree(p); }
    return f;
}

std::string HttpGet(const wchar_t* host, const std::wstring& path) {
    std::string body;
    HINTERNET ses = WinHttpOpen(L"ShellProprio/1.0", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!ses) return body;
    WinHttpSetTimeouts(ses, 5000, 5000, 8000, 8000);
    HINTERNET con = WinHttpConnect(ses, host, INTERNET_DEFAULT_HTTPS_PORT, 0);
    HINTERNET req = con ? WinHttpOpenRequest(con, L"GET", path.c_str(), nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE) : nullptr;
    if (req && WinHttpSendRequest(req, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) && WinHttpReceiveResponse(req, nullptr)) {
        DWORD status = 0, sz = sizeof(status);
        WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, nullptr, &status, &sz, nullptr);
        DWORD avail = 0;
        while (WinHttpQueryDataAvailable(req, &avail) && avail && body.size() < 256 * 1024) {
            std::string chunk(avail, '\0'); DWORD got = 0;
            if (!WinHttpReadData(req, chunk.data(), avail, &got) || !got) break;
            body.append(chunk.data(), got);
        }
        if (status != 200) body.clear();
    }
    if (req) WinHttpCloseHandle(req);
    if (con) WinHttpCloseHandle(con);
    WinHttpCloseHandle(ses);
    return body;
}

void Fetch() {
    if (g_fetching.exchange(true)) return;
    static cidade::Padrao def;
    std::wstring lat = shell::Setting(L"tempoLat", def.lat.c_str()), lon = shell::Setting(L"tempoLon", def.lon.c_str());
    std::thread([lat, lon] {
        std::wstring path = L"/v1/forecast?latitude=" + lat + L"&longitude=" + lon +
            L"&current=temperature_2m,weather_code,is_day&hourly=temperature_2m,weather_code,is_day"
            L"&daily=temperature_2m_max,temperature_2m_min,sunrise,sunset&timezone=auto&forecast_days=3&timeformat=unixtime";
        std::string body = HttpGet(L"api.open-meteo.com", path);
        Weather w;
        if (!body.empty() && Parse(body, w)) {
            { std::lock_guard<std::mutex> lk(g_mx); g_wx = w; }
            FILE* fp = nullptr;
            if (!_wfopen_s(&fp, CachePath().c_str(), L"wb") && fp) { fwrite(body.data(), 1, body.size(), fp); fclose(fp); }
            Log(L"widgets: tempo atualizado (%.1f°, código %d)", w.temp, w.code);
            PostMessageW(g_timer, WM_WX_READY, 0, 0);
        } else Log(L"widgets: não deu para buscar o tempo (%zu bytes)", body.size());
        g_fetching = false;
    }).detach();
}

void LoadCache() {
    FILE* fp = nullptr;
    if (_wfopen_s(&fp, CachePath().c_str(), L"rb") || !fp) return;
    std::string body; char buf[8192]; size_t n;
    while ((n = fread(buf, 1, sizeof(buf), fp)) > 0) body.append(buf, n);
    fclose(fp);
    Weather w;
    if (Parse(body, w)) { std::lock_guard<std::mutex> lk(g_mx); g_wx = w; }
}

enum Icon { I_SUN, I_MOON, I_PARTLY, I_PARTLY_NIGHT, I_CLOUD, I_FOG, I_DRIZZLE, I_RAIN, I_SNOW, I_THUNDER };
Icon IconOf(int code, bool day) {
    if (code == 0) return day ? I_SUN : I_MOON;
    if (code <= 2) return day ? I_PARTLY : I_PARTLY_NIGHT;
    if (code == 3) return I_CLOUD;
    if (code == 45 || code == 48) return I_FOG;
    if (code >= 51 && code <= 57) return I_DRIZZLE;
    if ((code >= 61 && code <= 67) || (code >= 80 && code <= 82)) return I_RAIN;
    if ((code >= 71 && code <= 77) || code == 85 || code == 86) return I_SNOW;
    if (code >= 95) return I_THUNDER;
    return I_CLOUD;
}
const wchar_t* ConditionOf(int code, bool day) {
    if (code == 0) return day ? Tr(L"Ensolarado") : Tr(L"Céu Limpo");
    if (code == 1) return day ? Tr(L"Predom. Ensolarado") : Tr(L"Predom. Limpo");
    if (code == 2) return Tr(L"Parcialmente Nublado");
    if (code == 3) return Tr(L"Nublado");
    if (code == 45 || code == 48) return Tr(L"Neblina");
    if (code >= 51 && code <= 57) return Tr(L"Garoa");
    if (code == 65 || code == 82) return Tr(L"Chuva Forte");
    if (code == 66 || code == 67) return Tr(L"Chuva Congelada");
    if ((code >= 61 && code <= 63) || code == 80 || code == 81) return Tr(L"Chuva");
    if ((code >= 71 && code <= 77) || code == 85 || code == 86) return Tr(L"Neve");
    if (code >= 95) return Tr(L"Tempestades");
    return Tr(L"Nublado");
}

// hora local da cidade do tempo, a partir de um instante unix
int LocalMinuteOfDay(double t, int off) { long long s = (long long)t + off; s %= 86400; if (s < 0) s += 86400; return (int)(s / 60); }
std::wstring HourMin(double t, int off) { int m = LocalMinuteOfDay(t, off); wchar_t b[16]; swprintf_s(b, L"%02d:%02d", m / 60, m % 60); return b; }

// ---------------------------------------------------------------- desenho
D2D1_COLOR_F C(float r, float g, float b, float a = 1) { return D2D1::ColorF(r, g, b, a); }
const D2D1_COLOR_F WHITE = { 1, 1, 1, 1 }, ORANGE = { 1, 0.584f, 0, 1 }, RED = { 1, 0.231f, 0.188f, 1 };

void Txt(ID2D1DeviceContext* dc, ID2D1SolidColorBrush* br, const std::wstring& s, float size, DWRITE_FONT_WEIGHT wgt,
         DWRITE_TEXT_ALIGNMENT al, D2D1_RECT_F r, D2D1_COLOR_F c, bool display = false) {
    IDWriteTextFormat* tf = nullptr;
    if (FAILED(cjk::Format(ui::dw, display ? (ui::ArkeUI() ? L"Segoe UI Variable Display" : L"SF Pro Display") : ui::family.c_str(), nullptr, wgt, DWRITE_FONT_STYLE_NORMAL,
                                        DWRITE_FONT_STRETCH_NORMAL, size, L"pt-br", &tf)) || !tf) return;
    tf->SetTextAlignment(al);
    tf->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    tf->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    br->SetColor(c);
    dc->DrawText(s.c_str(), (UINT32)s.size(), tf, r, br, D2D1_DRAW_TEXT_OPTIONS_NONE);
    tf->Release();
}
float Width(const std::wstring& s, float size, DWRITE_FONT_WEIGHT wgt, bool display = false) {
    IDWriteTextFormat* tf = nullptr;
    if (FAILED(cjk::Format(ui::dw, display ? (ui::ArkeUI() ? L"Segoe UI Variable Display" : L"SF Pro Display") : ui::family.c_str(), nullptr, wgt, DWRITE_FONT_STYLE_NORMAL,
                                        DWRITE_FONT_STRETCH_NORMAL, size, L"pt-br", &tf)) || !tf) return 0;
    float w = ui::TextWidth(tf, s);
    tf->Release();
    return w;
}

ID2D1StrokeStyle* RoundCaps(ID2D1DeviceContext* dc) {
    ID2D1Factory* f = nullptr; dc->GetFactory(&f);
    ID2D1StrokeStyle* st = nullptr;
    if (f) { f->CreateStrokeStyle(D2D1::StrokeStyleProperties(D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND, D2D1_CAP_STYLE_ROUND), nullptr, 0, &st); f->Release(); }
    return st;
}

ID2D1Geometry* Combine(ID2D1Factory* f, ID2D1Geometry* a, ID2D1Geometry* b, D2D1_COMBINE_MODE mode) {
    ID2D1PathGeometry* p = nullptr;
    if (a && b && SUCCEEDED(f->CreatePathGeometry(&p))) {
        ID2D1GeometrySink* s = nullptr;
        if (SUCCEEDED(p->Open(&s))) { a->CombineWithGeometry(b, mode, nullptr, s); s->Close(); s->Release(); }
    }
    if (a) a->Release();
    if (b) b->Release();
    return p;
}
ID2D1Geometry* Circle(ID2D1Factory* f, float x, float y, float r) {
    ID2D1EllipseGeometry* e = nullptr; f->CreateEllipseGeometry(D2D1::Ellipse({ x, y }, r, r), &e); return e;
}
// nuvem do SF Symbols: três bolhas sobre uma base arredondada (s = tamanho do símbolo)
ID2D1Geometry* Cloud(ID2D1Factory* f, float cx, float cy, float s) {
    ID2D1RoundedRectangleGeometry* rr = nullptr;
    f->CreateRoundedRectangleGeometry(D2D1::RoundedRect(D2D1::RectF(cx - 0.40f * s, cy + 0.02f * s, cx + 0.44f * s, cy + 0.25f * s), 0.115f * s, 0.115f * s), &rr);
    ID2D1Geometry* g = Combine(f, Circle(f, cx - 0.19f * s, cy + 0.05f * s, 0.20f * s), Circle(f, cx + 0.04f * s, cy - 0.06f * s, 0.27f * s), D2D1_COMBINE_MODE_UNION);
    g = Combine(f, g, Circle(f, cx + 0.26f * s, cy + 0.08f * s, 0.17f * s), D2D1_COMBINE_MODE_UNION);
    return Combine(f, g, rr, D2D1_COMBINE_MODE_UNION);
}
ID2D1Geometry* Moon(ID2D1Factory* f, float cx, float cy, float s) {
    return Combine(f, Circle(f, cx, cy, 0.32f * s), Circle(f, cx + 0.19f * s, cy - 0.13f * s, 0.27f * s), D2D1_COMBINE_MODE_EXCLUDE);
}

void Sun(ID2D1DeviceContext* dc, ID2D1SolidColorBrush* br, ID2D1StrokeStyle* st, float cx, float cy, float s, D2D1_COLOR_F c) {
    br->SetColor(c);
    dc->FillEllipse(D2D1::Ellipse({ cx, cy }, 0.2f * s, 0.2f * s), br);
    for (int i = 0; i < 8; i++) {
        float a = i * PI / 4, dx = std::sin(a), dy = -std::cos(a);
        dc->DrawLine({ cx + dx * 0.31f * s, cy + dy * 0.31f * s }, { cx + dx * 0.44f * s, cy + dy * 0.44f * s }, br, 0.075f * s, st);
    }
}

// símbolos do tempo no estilo multicolorido do SF Symbols (mono: tudo branco, para o vidro do modo escuro)
void DrawIcon(ID2D1DeviceContext* dc, ID2D1SolidColorBrush* br, Icon ic, float cx, float cy, float s, bool mono) {
    ID2D1Factory* f = nullptr; dc->GetFactory(&f);
    if (!f) return;
    ID2D1StrokeStyle* st = RoundCaps(dc);
    D2D1_COLOR_F yellow = mono ? WHITE : C(1, 0.84f, 0.04f), drop = mono ? WHITE : C(0.39f, 0.78f, 1), cloud = WHITE;
    auto fill = [&](ID2D1Geometry* g, D2D1_COLOR_F c) { if (g) { br->SetColor(c); dc->FillGeometry(g, br); g->Release(); } };
    float ccy = cy - 0.12f * s;  // nuvem mais alta quando tem algo caindo embaixo
    switch (ic) {
    case I_SUN: Sun(dc, br, st, cx, cy, s, yellow); break;
    case I_MOON: fill(Moon(f, cx, cy, s), WHITE); break;
    case I_PARTLY:
        Sun(dc, br, st, cx - 0.14f * s, cy - 0.14f * s, 0.78f * s, yellow);
        fill(Cloud(f, cx + 0.08f * s, cy + 0.06f * s, 0.82f * s), cloud);
        break;
    case I_PARTLY_NIGHT:
        fill(Moon(f, cx - 0.14f * s, cy - 0.16f * s, 0.72f * s), WHITE);
        fill(Cloud(f, cx + 0.08f * s, cy + 0.06f * s, 0.82f * s), cloud);
        break;
    case I_CLOUD: fill(Cloud(f, cx, cy, s), cloud); break;
    case I_FOG:
        fill(Cloud(f, cx, cy - 0.1f * s, 0.88f * s), cloud);
        br->SetColor(C(1, 1, 1, mono ? 1 : 0.85f));
        dc->DrawLine({ cx - 0.36f * s, cy + 0.28f * s }, { cx + 0.36f * s, cy + 0.28f * s }, br, 0.07f * s, st);
        dc->DrawLine({ cx - 0.26f * s, cy + 0.40f * s }, { cx + 0.30f * s, cy + 0.40f * s }, br, 0.07f * s, st);
        break;
    case I_DRIZZLE: case I_RAIN: case I_SNOW: case I_THUNDER: {
        fill(Cloud(f, cx, ccy, 0.92f * s), cloud);
        br->SetColor(ic == I_SNOW ? WHITE : drop);
        if (ic == I_THUNDER) {
            ID2D1PathGeometry* p = nullptr;
            if (SUCCEEDED(f->CreatePathGeometry(&p))) {
                ID2D1GeometrySink* sk = nullptr; p->Open(&sk);
                D2D1_POINT_2F pts[] = { { cx + 0.02f * s, cy + 0.12f * s }, { cx - 0.12f * s, cy + 0.33f * s }, { cx - 0.01f * s, cy + 0.33f * s },
                                        { cx - 0.06f * s, cy + 0.50f * s }, { cx + 0.12f * s, cy + 0.26f * s }, { cx + 0.01f * s, cy + 0.26f * s } };
                sk->BeginFigure(pts[0], D2D1_FIGURE_BEGIN_FILLED); sk->AddLines(pts + 1, 5); sk->EndFigure(D2D1_FIGURE_END_CLOSED);
                sk->Close(); sk->Release();
                br->SetColor(yellow); dc->FillGeometry(p, br); p->Release();
            }
            break;
        }
        for (int i = -1; i <= 1; i++) {
            float x = cx + i * 0.19f * s, y = cy + 0.22f * s;
            if (ic == I_RAIN) dc->DrawLine({ x + 0.04f * s, y }, { x - 0.04f * s, y + 0.2f * s }, br, 0.075f * s, st);
            else if (ic == I_DRIZZLE) { dc->FillEllipse(D2D1::Ellipse({ x, y + 0.06f * s }, 0.045f * s, 0.045f * s), br); dc->FillEllipse(D2D1::Ellipse({ x - 0.04f * s, y + 0.2f * s }, 0.045f * s, 0.045f * s), br); }
            else dc->FillEllipse(D2D1::Ellipse({ x, y + 0.12f * s + (i == 0 ? 0.06f * s : 0) }, 0.06f * s, 0.06f * s), br);
        }
        break;
    }
    }
    if (st) st->Release();
    f->Release();
}

ID2D1LinearGradientBrush* Gradient(ID2D1DeviceContext* dc, float y0, float y1, D2D1_COLOR_F a, D2D1_COLOR_F b) {
    D2D1_GRADIENT_STOP stops[] = { { 0, a }, { 1, b } };
    ID2D1GradientStopCollection* sc = nullptr; ID2D1LinearGradientBrush* lb = nullptr;
    dc->CreateGradientStopCollection(stops, 2, &sc);
    if (sc) { dc->CreateLinearGradientBrush(D2D1::LinearGradientBrushProperties({ 0, y0 }, { 0, y1 }), sc, &lb); sc->Release(); }
    return lb;
}
// céu do app Tempo: azul de dia, noite escura, cinza com nuvem ou chuva
void Sky(ID2D1DeviceContext* dc, float w, float h, int code, bool day) {
    D2D1_COLOR_F a, b;
    bool rain = code >= 51, cloudy = code == 3 || code == 45 || code == 48;
    if (day) {
        if (rain) { a = C(0.29f, 0.35f, 0.43f); b = C(0.45f, 0.51f, 0.59f); }
        else if (cloudy) { a = C(0.40f, 0.49f, 0.60f); b = C(0.58f, 0.66f, 0.75f); }
        else { a = C(0.16f, 0.40f, 0.74f); b = C(0.36f, 0.60f, 0.88f); }
    } else {
        if (rain || cloudy) { a = C(0.12f, 0.14f, 0.19f); b = C(0.24f, 0.27f, 0.33f); }
        else { a = C(0.03f, 0.06f, 0.16f); b = C(0.12f, 0.19f, 0.35f); }
    }
    if (auto* lb = Gradient(dc, 0, h, a, b)) { dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(0, 0, w, h), WidgetRadius(), WidgetRadius()), lb); lb->Release(); }
}

// mostrador analógico (relógio e relógio mundial)
// Tahoe, "Estilo de ícones e widgets" Transparente ou Tingido (macOS 26): o widget vira vidro claro e tudo por cima
// fica branco — os mostradores também (anel translúcido, ponteiros e números brancos)
bool g_vidroWidgets;
void Face(ID2D1DeviceContext* dc, ID2D1SolidColorBrush* br, ID2D1StrokeStyle* st, float cx, float cy, float R,
          D2D1_COLOR_F face, D2D1_COLOR_F ink, float numSize, bool ticks, const SYSTEMTIME& t) {
    if (g_vidroWidgets) { face = C(1, 1, 1, 0.14f); ink = WHITE; }
    br->SetColor(face);
    dc->FillEllipse(D2D1::Ellipse({ cx, cy }, R, R), br);
    if (ticks) {
        D2D1_COLOR_F tc = ink; tc.a *= 0.35f; br->SetColor(tc);
        for (int i = 0; i < 60; i++) {
            if (i % 5 == 0) continue;
            float a = i * PI / 30, dx = std::sin(a), dy = -std::cos(a);
            dc->DrawLine({ cx + dx * R * 0.93f, cy + dy * R * 0.93f }, { cx + dx * R * 0.97f, cy + dy * R * 0.97f }, br, std::max(0.8f, R * 0.012f));
        }
    }
    float nr = R * (ticks ? 0.79f : 0.74f);
    for (int i = 1; i <= 12; i++) {
        float a = i * PI / 6, x = cx + std::sin(a) * nr, y = cy - std::cos(a) * nr;
        Txt(dc, br, std::to_wstring(i), numSize, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER,
            D2D1::RectF(x - numSize, y - numSize * 0.75f, x + numSize, y + numSize * 0.75f), ink);
    }
    float sec = t.wSecond + t.wMilliseconds / 1000.f;
    float mn = t.wMinute + sec / 60, hr = (t.wHour % 12) + mn / 60;
    auto hand = [&](float frac, float from, float to, float width) {
        float a = frac * 2 * PI, dx = std::sin(a), dy = -std::cos(a);
        dc->DrawLine({ cx + dx * from, cy + dy * from }, { cx + dx * to, cy + dy * to }, br, width, st);
    };
    br->SetColor(ink);
    hand(hr / 12, 0, R * 0.14f, std::max(1.2f, R * 0.028f));
    hand(hr / 12, R * 0.14f, R * 0.50f, R * 0.075f);
    hand(mn / 60, 0, R * 0.14f, std::max(1.2f, R * 0.028f));
    hand(mn / 60, R * 0.14f, R * 0.84f, R * 0.075f);
    dc->FillEllipse(D2D1::Ellipse({ cx, cy }, R * 0.06f, R * 0.06f), br);
    br->SetColor(ORANGE);
    hand(sec / 60, -R * 0.16f, R * 0.90f, std::max(1.f, R * 0.018f));
    dc->FillEllipse(D2D1::Ellipse({ cx, cy }, R * 0.045f, R * 0.045f), br);
    br->SetColor(face);
    dc->FillEllipse(D2D1::Ellipse({ cx, cy }, R * 0.017f, R * 0.017f), br);
}

// ---------------------------------------------------------------- relógio mundial
struct CityTz { std::wstring name, tz; };
std::vector<CityTz> Cities() {
    // ajustes.txt: relogioCidades=Cupertino|Pacific Standard Time;Tóquio|Tokyo Standard Time;...
    std::wstring s = shell::Setting(L"relogioCidades",
        L"Cupertino|Pacific Standard Time;Tóquio|Tokyo Standard Time;Sydney|AUS Eastern Standard Time;Paris|Romance Standard Time");
    std::vector<CityTz> v;
    size_t p = 0;
    while (p < s.size() && v.size() < 4) {
        size_t e = s.find(L';', p); if (e == std::wstring::npos) e = s.size();
        std::wstring item = s.substr(p, e - p);
        size_t bar = item.find(L'|');
        if (bar != std::wstring::npos) v.push_back({ item.substr(0, bar), item.substr(bar + 1) });
        p = e + 1;
    }
    return v;
}
bool TimeIn(const std::wstring& key, const SYSTEMTIME& utc, SYSTEMTIME& out) {
    static std::map<std::wstring, DYNAMIC_TIME_ZONE_INFORMATION> cache;
    auto it = cache.find(key);
    if (it == cache.end()) {
        DYNAMIC_TIME_ZONE_INFORMATION d{};
        for (DWORD i = 0; EnumDynamicTimeZoneInformation(i, &d) == ERROR_SUCCESS; i++)
            if (!_wcsicmp(d.TimeZoneKeyName, key.c_str())) { it = cache.emplace(key, d).first; break; }
        if (it == cache.end()) return false;
    }
    return SystemTimeToTzSpecificLocalTimeEx(&it->second, &utc, &out) != FALSE;
}
long long Minutes(const SYSTEMTIME& t) { FILETIME f; SystemTimeToFileTime(&t, &f); return (long long)(((ULONGLONG)f.dwHighDateTime << 32 | f.dwLowDateTime) / 600000000ULL); }

// uma cidade: o mostrador, o nome e, embaixo, "Hoje"/"Amanhã" e a diferença de horas (numa linha só se `junto`)
void WorldOne(ID2D1DeviceContext* dc, ID2D1SolidColorBrush* br, ID2D1StrokeStyle* st, const CityTz& c, const SYSTEMTIME& utc, const SYSTEMTIME& local,
              float cx, float cy, float R, float col, bool dark, bool junto) {
    SYSTEMTIME t;
    if (!TimeIn(c.tz, utc, t)) return;
    t.wMilliseconds = local.wMilliseconds;
    bool night = t.wHour < 6 || t.wHour >= 18;
    D2D1_COLOR_F face, ink;
    if (dark) { face = night ? C(0, 0, 0, 0.30f) : C(1, 1, 1, 0.88f); ink = night ? WHITE : C(0, 0, 0); }
    else { face = night ? C(0.23f, 0.23f, 0.24f) : WHITE; ink = night ? WHITE : C(0, 0, 0); }
    Face(dc, br, st, cx, cy, R, face, ink, R * 0.26f, false, t);
    float y = cy + R + 6;
    Txt(dc, br, Tr(c.name.c_str()), 12.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER, D2D1::RectF(cx - col / 2, y, cx + col / 2, y + 18), WHITE);
    long long diff = Minutes(t) - Minutes(local);
    int dayDiff = (int)((t.wYear * 10000 + t.wMonth * 100 + t.wDay) > (local.wYear * 10000 + local.wMonth * 100 + local.wDay)) -
                  (int)((t.wYear * 10000 + t.wMonth * 100 + t.wDay) < (local.wYear * 10000 + local.wMonth * 100 + local.wDay));
    D2D1_COLOR_F sub = C(1, 1, 1, 0.55f);
    std::wstring dia = dayDiff > 0 ? Tr(L"Amanhã") : dayDiff < 0 ? Tr(L"Ontem") : Tr(L"Hoje");
    long long ad = diff < 0 ? -diff : diff;
    wchar_t b[24];
    if (ad % 60) swprintf_s(b, Tr(L"%ls%lld:%02lld H"), diff < 0 ? L"−" : L"+", ad / 60, ad % 60);
    else swprintf_s(b, Tr(L"%ls%lld H"), diff < 0 ? L"−" : L"+", ad / 60);
    if (junto) Txt(dc, br, dia + L", " + b, 10, DWRITE_FONT_WEIGHT_MEDIUM, DWRITE_TEXT_ALIGNMENT_CENTER, D2D1::RectF(cx - col / 2, y + 18, cx + col / 2, y + 33), sub);
    else {
        Txt(dc, br, dia, 10, DWRITE_FONT_WEIGHT_MEDIUM, DWRITE_TEXT_ALIGNMENT_CENTER, D2D1::RectF(cx - col / 2, y + 18, cx + col / 2, y + 33), sub);
        Txt(dc, br, b, 10, DWRITE_FONT_WEIGHT_MEDIUM, DWRITE_TEXT_ALIGNMENT_CENTER, D2D1::RectF(cx - col / 2, y + 32, cx + col / 2, y + 47), sub);
    }
}

// pequeno: a primeira cidade grande; médio: as quatro numa fileira; grande: as quatro em 2 × 2
void PaintWorld(ID2D1DeviceContext* dc, ID2D1SolidColorBrush* br, ID2D1StrokeStyle* st, float w, float h, bool dark) {
    if (!dark) { br->SetColor(C(0.11f, 0.11f, 0.118f)); dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(0, 0, w, h), WidgetRadius(), WidgetRadius()), br); }
    SYSTEMTIME utc, local; GetSystemTime(&utc); GetLocalTime(&local);
    auto cities = Cities();
    if (cities.empty()) return;
    if (w < SMALL + 1) { WorldOne(dc, br, st, cities[0], utc, local, w / 2, 64, 46, w, dark, true); return; }
    if (h > SMALL + 1) {
        for (size_t i = 0; i < cities.size() && i < 4; i++) {
            float cx = w / 4 + (i % 2) * w / 2, cy = 72 + (i / 2) * (h / 2);
            WorldOne(dc, br, st, cities[i], utc, local, cx, cy, 50, w / 2, dark, true);
        }
        return;
    }
    float col = w / 4;
    for (size_t i = 0; i < cities.size(); i++) WorldOne(dc, br, st, cities[i], utc, local, col * (i + 0.5f), 60, 33, col, dark, false);
}

// ---------------------------------------------------------------- tempo
void PaintWeather(ID2D1DeviceContext* dc, ID2D1SolidColorBrush* br, float w, float h, bool dark) {
    Weather wx; { std::lock_guard<std::mutex> lk(g_mx); wx = g_wx; }
    if (!dark) Sky(dc, w, h, wx.ok ? wx.code : 0, wx.ok ? wx.day : true);
    std::wstring city = Tr(City());  // a cidade padrão (inglês, cidade_padrao.h) no idioma do WacOS
    wchar_t b[64];
    if (w < SMALL + 1) {  // pequeno: a cidade, a temperatura grande e, embaixo, o ícone, a condição e a máxima/mínima
        dc->PushAxisAlignedClip(D2D1::RectF(0, 0, w - 12, h), D2D1_ANTIALIAS_MODE_ALIASED);
        Txt(dc, br, city, 14, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING, D2D1::RectF(16, 12, 400, 30), WHITE);
        dc->PopAxisAlignedClip();
        if (wx.ok) swprintf_s(b, L"%ld°", lround(TF(wx.temp))); else wcscpy_s(b, L"--°");
        Txt(dc, br, b, 40, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_LEADING, D2D1::RectF(13, 30, w, 80), WHITE, true);
        if (!wx.ok) return;
        DrawIcon(dc, br, IconOf(wx.code, wx.day), 27, 104, 18, dark);
        Txt(dc, br, ConditionOf(wx.code, wx.day), 12, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING, D2D1::RectF(16, 118, w - 10, 136), WHITE);
        swprintf_s(b, Tr(L"Máx.: %ld° Mín.: %ld°"), lround(TF(wx.hi)), lround(TF(wx.lo)));
        Txt(dc, br, b, 12, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING, D2D1::RectF(16, 136, w - 10, 154), WHITE);
        return;
    }
    Txt(dc, br, city, 15, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING, D2D1::RectF(17, 12, 250, 32), WHITE);
    {   // seta de localização (location.fill)
        float x = 17 + Width(city, 15, DWRITE_FONT_WEIGHT_SEMI_BOLD) + 5, y = 22;
        ID2D1Factory* f = nullptr; dc->GetFactory(&f);
        ID2D1PathGeometry* p = nullptr;
        if (f && SUCCEEDED(f->CreatePathGeometry(&p))) {
            ID2D1GeometrySink* sk = nullptr; p->Open(&sk);
            D2D1_POINT_2F pts[] = { { x + 9, y - 5 }, { x + 5, y + 5 }, { x + 4, y + 1 }, { x, y } };
            sk->BeginFigure(pts[0], D2D1_FIGURE_BEGIN_FILLED); sk->AddLines(pts + 1, 3); sk->EndFigure(D2D1_FIGURE_END_CLOSED);
            sk->Close(); sk->Release();
            br->SetColor(WHITE); dc->FillGeometry(p, br); p->Release();
        }
        if (f) f->Release();
    }
    if (wx.ok) swprintf_s(b, L"%ld°", lround(TF(wx.temp))); else wcscpy_s(b, L"--°");
    Txt(dc, br, b, 44, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_LEADING, D2D1::RectF(14, 32, 200, 86), WHITE, true);
    if (!wx.ok) {
        Txt(dc, br, Tr(L"Buscando o tempo…"), 13, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER, D2D1::RectF(0, 110, w, 140), C(1, 1, 1, 0.7f));
        return;
    }
    DrawIcon(dc, br, IconOf(wx.code, wx.day), w - 26, 24, 22, dark);
    Txt(dc, br, ConditionOf(wx.code, wx.day), 13, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_TRAILING, D2D1::RectF(120, 38, w - 17, 56), WHITE);
    swprintf_s(b, Tr(L"Máx.: %ld° Mín.: %ld°"), lround(TF(wx.hi)), lround(TF(wx.lo)));
    Txt(dc, br, b, 13, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_TRAILING, D2D1::RectF(120, 57, w - 17, 75), WHITE);
    // próximas horas: 6 no médio, 18 (três fileiras) no grande
    double now = (double)time(nullptr);
    size_t first = 0;
    while (first < wx.hours.size() && wx.hours[first].t <= now) first++;
    float pitch = (w - 34) / 6;
    int fileiras = h > SMALL + 1 ? 3 : 1;
    for (int f = 0; f < fileiras; f++) {
        float dy = f * 86.f;
        if (f) { br->SetColor(C(1, 1, 1, 0.18f)); dc->DrawLine({ 17, 86 + dy }, { w - 17, 86 + dy }, br, 1); }
        for (int i = 0; i < 6 && first + f * 6 + i < wx.hours.size(); i++) {
            auto& hr = wx.hours[first + f * 6 + i];
            float cx = 17 + pitch * (i + 0.5f);
            swprintf_s(b, L"%dh", LocalMinuteOfDay(hr.t, wx.utcOffset) / 60);
            Txt(dc, br, b, 11, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER, D2D1::RectF(cx - 30, 92 + dy, cx + 30, 108 + dy), C(1, 1, 1, 0.75f));
            DrawIcon(dc, br, IconOf(hr.code, hr.day), cx, 125 + dy, 21, dark);
            swprintf_s(b, L"%ld°", lround(TF(hr.temp)));
            Txt(dc, br, b, 13, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER, D2D1::RectF(cx - 30, 144 + dy, cx + 30, 162 + dy), WHITE);
        }
    }
}

// ---------------------------------------------------------------- relógio
// pequeno: o mostrador; grande: o mostrador maior; médio: o mostrador à esquerda e a hora e a data por extenso à direita
void PaintClock(ID2D1DeviceContext* dc, ID2D1SolidColorBrush* br, ID2D1StrokeStyle* st, float w, float h, bool dark) {
    SYSTEMTIME t; GetLocalTime(&t);
    D2D1_COLOR_F face = dark ? C(0.07f, 0.07f, 0.08f, 0.92f) : WHITE, ink = dark ? WHITE : C(0, 0, 0);
    if (h > SMALL + 1) { Face(dc, br, st, w / 2, h / 2, 160, face, ink, 40, true, t); return; }
    if (w < SMALL + 1) { Face(dc, br, st, w / 2, h / 2, 75, face, ink, 20, true, t); return; }
    Face(dc, br, st, h / 2, h / 2, 75, face, ink, 20, true, t);
    D2D1_COLOR_F txt = dark ? WHITE : C(0, 0, 0, 0.85f), sub = dark ? C(1, 1, 1, 0.6f) : C(0, 0, 0, 0.5f);
    wchar_t b[16]; swprintf_s(b, L"%d:%02d", t.wHour, t.wMinute);
    Txt(dc, br, b, 44, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING, D2D1::RectF(h + 4, 42, w - 12, 96), txt, true);
    Txt(dc, br, idioma::Cap(idioma::DayName(t.wDayOfWeek)), 14, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING, D2D1::RectF(h + 6, 98, w - 12, 116), sub);
    Txt(dc, br, idioma::Date(t, 1), 13, DWRITE_FONT_WEIGHT_MEDIUM, DWRITE_TEXT_ALIGNMENT_LEADING, D2D1::RectF(h + 6, 116, w - 12, 134), sub);
}

// ---------------------------------------------------------------- calendário
void PaintCalendar(ID2D1DeviceContext* dc, ID2D1SolidColorBrush* br, float w, float h, bool dark) {
    if (!dark) { br->SetColor(WHITE); dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(0, 0, w, h), WidgetRadius(), WidgetRadius()), br); }
    static const wchar_t* months[] = { L"JANEIRO", L"FEVEREIRO", L"MARÇO", L"ABRIL", L"MAIO", L"JUNHO", L"JULHO", L"AGOSTO", L"SETEMBRO", L"OUTUBRO", L"NOVEMBRO", L"DEZEMBRO" };
    SYSTEMTIME t; GetLocalTime(&t);
    // médio: o dia da semana e o número grande à esquerda, o mês à direita; grande: o mês com tudo em dobro
    float k = h > SMALL + 1 ? 2.f : 1.f, ox = w > SMALL + 1 && h < SMALL + 1 ? w - SMALL : (w - SMALL * k) / 2;
    if (k == 1 && w > SMALL + 1) {
        Txt(dc, br, idioma::Cap(idioma::DayName(t.wDayOfWeek)), 13, DWRITE_FONT_WEIGHT_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING, D2D1::RectF(18, 16, ox, 34), RED);
        Txt(dc, br, std::to_wstring(t.wDay), 72, DWRITE_FONT_WEIGHT_NORMAL, DWRITE_TEXT_ALIGNMENT_LEADING, D2D1::RectF(14, 30, ox, 120), dark ? WHITE : C(0, 0, 0), true);
        br->SetColor(dark ? C(1, 1, 1, 0.15f) : C(0, 0, 0, 0.10f));
        dc->DrawLine({ ox, 18 }, { ox, h - 18 }, br, 1);
    }
    Txt(dc, br, Tr(months[t.wMonth - 1]), 11 * k, DWRITE_FONT_WEIGHT_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING, D2D1::RectF(ox + 16 * k, 16 * k, w, 33 * k), RED);
    SYSTEMTIME f = t; f.wDay = 1; f.wHour = 12; FILETIME ft; SystemTimeToFileTime(&f, &ft); FileTimeToSystemTime(&ft, &f);
    int startDow = f.wDayOfWeek;
    static const int dim[] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
    int days = dim[t.wMonth - 1] + (t.wMonth == 2 && ((t.wYear % 4 == 0 && t.wYear % 100) || t.wYear % 400 == 0));
    int rows = (startDow + days + 6) / 7;
    D2D1_COLOR_F ink = dark ? WHITE : C(0, 0, 0), weekend = dark ? C(1, 1, 1, 0.45f) : C(0, 0, 0, 0.40f);
    std::wstring heads = idioma::En() ? L"SMTWTFS" : idioma::Pt() ? L"DSTQQSS" : L"";
    if (heads.empty())  // os outros idiomas: a inicial do nome mais curto do Windows ("D L M M J V S", "日月火水木金土")
        for (int c = 0; c < 7; c++) { std::wstring n = idioma::Cap(idioma::DayName(c, 2)); heads += n.empty() ? L'?' : n[0]; }
    float pitchX = 21.2f * k, x0 = ox + 21 * k, top = 44 * k, pitchY = (rows > 5 ? 17 : 19.8f) * k;
    for (int c = 0; c < 7; c++) {
        wchar_t s[2] = { heads[c], 0 };
        Txt(dc, br, s, 10 * k, DWRITE_FONT_WEIGHT_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER, D2D1::RectF(x0 + c * pitchX - 10 * k, top - 8 * k, x0 + c * pitchX + 10 * k, top + 8 * k),
            dark ? C(1, 1, 1, 0.55f) : C(0, 0, 0, 0.45f));
    }
    for (int d = 1; d <= days; d++) {
        int cell = startDow + d - 1, c = cell % 7, r = cell / 7;
        float cx = x0 + c * pitchX, cy = top + 20 * k + r * pitchY;
        bool today = d == t.wDay;
        if (today) { br->SetColor(RED); dc->FillEllipse(D2D1::Ellipse({ cx, cy }, 9 * k, 9 * k), br); }
        Txt(dc, br, std::to_wstring(d), 11 * k, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_CENTER, D2D1::RectF(cx - 11 * k, cy - 8 * k, cx + 11 * k, cy + 8 * k),
            today ? WHITE : (c == 0 || c == 6) ? weekend : ink);
    }
}

// ---------------------------------------------------------------- nascer e pôr do sol
void PaintSun(ID2D1DeviceContext* dc, ID2D1SolidColorBrush* br, ID2D1StrokeStyle* st, float w, float h, bool dark) {
    Weather wx; { std::lock_guard<std::mutex> lk(g_mx); wx = g_wx; }
    if (!dark) Sky(dc, w, h, 0, wx.ok ? wx.day : true);
    double now = (double)time(nullptr);
    bool toSunset = false; double ev = 0, other = 0;
    if (wx.ok) {
        if (now < wx.sunrise[0]) { ev = wx.sunrise[0]; other = wx.sunset[0]; }
        else if (now < wx.sunset[0]) { toSunset = true; ev = wx.sunset[0]; other = wx.sunrise[1]; }
        else { ev = wx.sunrise[1]; other = wx.sunset[1]; }
    }
    // cabeçalho
    float hx = 16;
    Sun(dc, br, st, hx + 6, 22, 13, WHITE);
    Txt(dc, br, toSunset ? Tr(L"PÔR DO SOL") : Tr(L"NASCER DO SOL"), 11, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING,
        D2D1::RectF(hx + 16, 14, w, 30), C(1, 1, 1, 0.92f));
    Txt(dc, br, wx.ok ? HourMin(ev, wx.utcOffset) : L"--:--", 30, DWRITE_FONT_WEIGHT_SEMI_BOLD, DWRITE_TEXT_ALIGNMENT_LEADING,
        D2D1::RectF(hx - 1, 32, w, 68), WHITE, true);
    // curva do dia: meia-noite embaixo, meio-dia em cima; a linha do horizonte passa no nascer do sol
    float cy = 104, A = 18;
    auto yOf = [&](float u) { return cy + A * std::cos(2 * PI * u); };
    float horizon = wx.ok ? yOf(LocalMinuteOfDay(wx.sunrise[0], wx.utcOffset) / 1440.f) : cy;
    br->SetColor(C(1, 1, 1, 0.35f));
    dc->DrawLine({ 0, horizon }, { w, horizon }, br, 1);
    ID2D1Factory* f = nullptr; dc->GetFactory(&f);
    for (int pass = 0; pass < 2 && f; pass++) {  // abaixo do horizonte apagada, acima clara
        ID2D1PathGeometry* p = nullptr;
        if (FAILED(f->CreatePathGeometry(&p))) break;
        ID2D1GeometrySink* sk = nullptr; p->Open(&sk);
        sk->BeginFigure({ 0, yOf(0) }, D2D1_FIGURE_BEGIN_HOLLOW);
        for (int i = 1; i <= 96; i++) sk->AddLine({ w * i / 96.f, yOf(i / 96.f) });
        sk->EndFigure(D2D1_FIGURE_END_OPEN); sk->Close(); sk->Release();
        D2D1_RECT_F clip = pass == 0 ? D2D1::RectF(0, horizon, w, h) : D2D1::RectF(0, 0, w, horizon);
        dc->PushAxisAlignedClip(clip, D2D1_ANTIALIAS_MODE_ALIASED);
        br->SetColor(C(1, 1, 1, pass == 0 ? 0.30f : 0.85f));
        dc->DrawGeometry(p, br, 2, st);
        dc->PopAxisAlignedClip();
        p->Release();
    }
    if (f) f->Release();
    if (wx.ok) {
        float u = LocalMinuteOfDay(now, wx.utcOffset) / 1440.f, x = w * u, y = yOf(u);
        br->SetColor(C(1, 1, 1, 0.25f)); dc->FillEllipse(D2D1::Ellipse({ x, y }, 8, 8), br);
        br->SetColor(WHITE); dc->FillEllipse(D2D1::Ellipse({ x, y }, 5, 5), br);
        std::wstring bottom = std::wstring(toSunset ? Tr(L"Nascer do sol: ") : Tr(L"Pôr do sol: ")) + HourMin(other, wx.utcOffset);
        Txt(dc, br, bottom, 11, DWRITE_FONT_WEIGHT_MEDIUM, DWRITE_TEXT_ALIGNMENT_LEADING, D2D1::RectF(hx, 138, w, 156), C(1, 1, 1, 0.85f));
    }
}

// ---------------------------------------------------------------- janelas
// ================= Música, Energia (Power Hub) e Downloads (pedido de 12/2026), no desenho do Arke
// Arke palette on the widget's own surface (the back window is filled with k.surface under the Arke design)
const arke::Look& AK() { return ui::K(); }
// text formats of these widgets, made once (ui::Format makes a new one on every call)
IDWriteTextFormat* F(float size, DWRITE_FONT_WEIGHT w, bool icons = false, DWRITE_TEXT_ALIGNMENT a = DWRITE_TEXT_ALIGNMENT_LEADING) {
    static std::map<std::tuple<int, int, bool, int>, IDWriteTextFormat*> cache;
    auto key = std::make_tuple((int)std::lround(size * 10), (int)w, icons, (int)a);
    auto it = cache.find(key);
    if (it != cache.end()) return it->second;
    IDWriteTextFormat* tf = ui::Format(size, w, icons, a);
    cache[key] = tf;
    return tf;
}

D2D1_RECT_F g_mediaBtn[3];  // prev, play/pause, next (DIP, in the media widget)
std::vector<BYTE> g_artPx; UINT g_artW = 0, g_artH = 0; unsigned g_artGen = ~0u;
std::wstring g_mediaKey;

void Glyph(ID2D1DeviceContext* dc, ID2D1SolidColorBrush* br, wchar_t g, float size, D2D1_RECT_F r, D2D1_COLOR_F c) {
    IDWriteTextFormat* tf = F(size, DWRITE_FONT_WEIGHT_NORMAL, true, DWRITE_TEXT_ALIGNMENT_CENTER);
    if (!tf) return;
    tf->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    br->SetColor(c);
    dc->DrawText(&g, 1, tf, r, br);
}
void Ellip(ID2D1DeviceContext* dc, ID2D1SolidColorBrush* br, const std::wstring& s, float size, DWRITE_FONT_WEIGHT wgt, D2D1_RECT_F r, D2D1_COLOR_F c) {
    IDWriteTextFormat* tf = nullptr;
    if (FAILED(cjk::Format(ui::dw, ui::family.c_str(), nullptr, wgt, DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL, size, L"pt-br", &tf)) || !tf) return;
    tf->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    tf->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    IDWriteInlineObject* ell = nullptr; ui::dw->CreateEllipsisTrimmingSign(tf, &ell);
    DWRITE_TRIMMING tr{ DWRITE_TRIMMING_GRANULARITY_CHARACTER, 0, 0 }; tf->SetTrimming(&tr, ell);
    br->SetColor(c);
    dc->DrawText(s.c_str(), (UINT32)s.size(), tf, r, br, D2D1_DRAW_TEXT_OPTIONS_CLIP);
    if (ell) ell->Release();
    tf->Release();
}
void Bar(ID2D1DeviceContext* dc, ID2D1SolidColorBrush* br, D2D1_RECT_F r, float v, D2D1_COLOR_F fill) {
    float rad = (r.bottom - r.top) / 2;
    br->SetColor(AK().washStrong);
    dc->FillRoundedRectangle(D2D1::RoundedRect(r, rad, rad), br);
    if (v <= 0) return;
    D2D1_RECT_F f = r; f.right = r.left + (r.right - r.left) * std::clamp(v, 0.f, 1.f);
    if (f.right - f.left < rad * 2) f.right = f.left + rad * 2;
    br->SetColor(fill);
    dc->FillRoundedRectangle(D2D1::RoundedRect(f, rad, rad), br);
}
std::wstring Rate(double bps) {
    wchar_t b[64] = {};
    StrFormatByteSizeEx((ULONGLONG)std::max(0.0, bps), SFBS_FLAGS_ROUND_TO_NEAREST_DISPLAYED_DIGIT, b, 64);
    wchar_t o[96]; swprintf_s(o, Tr(L"%ls/s"), b);
    return o;
}
std::wstring Clock(double s) {
    if (s < 0) s = 0;
    int t = (int)s; wchar_t b[32];
    if (t >= 3600) swprintf_s(b, L"%d:%02d:%02d", t / 3600, t / 60 % 60, t % 60); else swprintf_s(b, L"%d:%02d", t / 60, t % 60);
    return b;
}
void Header(ID2D1DeviceContext* dc, ID2D1SolidColorBrush* br, wchar_t glyph, const std::wstring& title, const std::wstring& right, float w) {
    Glyph(dc, br, glyph, 14, D2D1::RectF(14, 12, 34, 32), AK().muted);
    Ellip(dc, br, title, 13, DWRITE_FONT_WEIGHT_SEMI_BOLD, D2D1::RectF(38, 12, right.empty() ? w - 14 : w - 110, 32), AK().ink);  // no right text: the title takes the row
    if (!right.empty()) {
        IDWriteTextFormat* tf = F(12, DWRITE_FONT_WEIGHT_NORMAL, false, DWRITE_TEXT_ALIGNMENT_TRAILING);
        if (tf) { tf->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER); br->SetColor(AK().muted); dc->DrawText(right.c_str(), (UINT32)right.size(), tf, D2D1::RectF(w - 160, 12, w - 14, 32), br); }
    }
}
void Center(ID2D1DeviceContext* dc, ID2D1SolidColorBrush* br, const std::wstring& s, D2D1_RECT_F r) {
    IDWriteTextFormat* tf = F(12.5f, DWRITE_FONT_WEIGHT_NORMAL, false, DWRITE_TEXT_ALIGNMENT_CENTER);
    if (!tf) return;
    tf->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    br->SetColor(AK().muted);
    dc->DrawText(s.c_str(), (UINT32)s.size(), tf, r, br);
}

void PaintMedia(ID2D1DeviceContext* dc, ID2D1SolidColorBrush* br, float w, float h) {
    ilhamidia::Now m = ilhamidia::Get(g_artGen);
    if (m.artGen != g_artGen) { g_artGen = m.artGen; g_artPx = std::move(m.art); g_artW = m.aw; g_artH = m.ah; }
    g_mediaKey = m.has ? m.title + L"\x1f" + m.artist + (m.playing ? L"\x1fp" : L"") : L"";
    const arke::Look& k = AK();
    for (auto& r : g_mediaBtn) r = {};
    if (!m.has) {
        Glyph(dc, br, 0xEC4F, 30, D2D1::RectF(0, h / 2 - 40, w, h / 2), k.subtle);
        Center(dc, br, Tr(L"Nada tocando"), D2D1::RectF(10, h / 2 + 4, w - 10, h / 2 + 30));
        return;
    }
    bool compact = w < SMALL + 1, large = h > SMALL + 1;
    float as = compact ? 56.f : large ? 196.f : h - 32;  // the cover
    D2D1_RECT_F art = large ? D2D1::RectF((w - as) / 2, 16, (w + as) / 2, 16 + as) : D2D1::RectF(16, 16, 16 + as, 16 + as);
    bool drew = false;
    if (!g_artPx.empty() && g_artW && g_artH && g_artPx.size() >= (size_t)g_artW * g_artH * 4) {
        ID2D1Bitmap* bm = nullptr;
        D2D1_BITMAP_PROPERTIES bp = D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
        if (SUCCEEDED(dc->CreateBitmap(D2D1::SizeU(g_artW, g_artH), g_artPx.data(), g_artW * 4, bp, &bm))) {
            ID2D1BitmapBrush* bb = nullptr;
            if (SUCCEEDED(dc->CreateBitmapBrush(bm, &bb))) {  // cover-fit, corner 8
                float s = std::max(as / g_artW, as / g_artH);
                bb->SetTransform(D2D1::Matrix3x2F::Scale(s, s) * D2D1::Matrix3x2F::Translation(art.left + (as - g_artW * s) / 2, art.top + (as - g_artH * s) / 2));
                bb->SetInterpolationMode(D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
                dc->FillRoundedRectangle(D2D1::RoundedRect(art, 8, 8), bb);
                bb->Release(); drew = true;
            }
            bm->Release();
        }
    }
    if (!drew) { br->SetColor(k.washStrong); dc->FillRoundedRectangle(D2D1::RoundedRect(art, 8, 8), br); Glyph(dc, br, 0xEC4F, as * 0.4f, art, k.muted); }
    float x = compact || large ? 16.f : art.right + 16, top = compact ? art.bottom + 10 : large ? art.bottom + 10 : 20.f;
    if (compact) {
        Ellip(dc, br, m.title, 13, DWRITE_FONT_WEIGHT_SEMI_BOLD, D2D1::RectF(x, top, w - 14, top + 18), k.ink);
        Ellip(dc, br, m.artist, 12, DWRITE_FONT_WEIGHT_NORMAL, D2D1::RectF(x, top + 18, w - 14, top + 34), k.muted);
    } else {
        Ellip(dc, br, m.title, 15, DWRITE_FONT_WEIGHT_SEMI_BOLD, D2D1::RectF(x, top, w - 16, top + 22), k.ink);
        Ellip(dc, br, m.artist, 13, DWRITE_FONT_WEIGHT_NORMAL, D2D1::RectF(x, top + 22, w - 16, top + 42), k.muted);
        if (m.len > 0) {
            Bar(dc, br, D2D1::RectF(x, top + 58, w - 16, top + 62), (float)(m.pos / m.len), k.ink);
            IDWriteTextFormat* tf = F(11, DWRITE_FONT_WEIGHT_NORMAL);
            if (tf) {
                tf->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                br->SetColor(k.subtle);
                std::wstring a = Clock(m.pos), b = L"-" + Clock(m.len - m.pos);
                dc->DrawText(a.c_str(), (UINT32)a.size(), tf, D2D1::RectF(x, top + 64, x + 80, top + 80), br);
                tf->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
                dc->DrawText(b.c_str(), (UINT32)b.size(), tf, D2D1::RectF(w - 96, top + 64, w - 16, top + 80), br);
                tf->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
            }
        }
    }
    // the three buttons: square ghost buttons (corner 8), play/pause filled with the ink
    float cy = h - 30, cx = compact || large ? w / 2 : (x + w - 16) / 2, gap = compact ? 44.f : 52.f;
    const wchar_t gl[3] = { 0xE892, (wchar_t)(m.playing ? 0xE769 : 0xE768), 0xE893 };
    for (int i = 0; i < 3; i++) {
        float bx = cx + (i - 1) * gap;
        g_mediaBtn[i] = D2D1::RectF(bx - 18, cy - 18, bx + 18, cy + 18);
        if (i == 1) {
            br->SetColor(k.ink);
            dc->FillRoundedRectangle(D2D1::RoundedRect(g_mediaBtn[i], 8, 8), br);
            Glyph(dc, br, gl[i], 16, g_mediaBtn[i], k.dark ? k.ground : k.surface);
        } else Glyph(dc, br, gl[i], 16, g_mediaBtn[i], k.muted);
    }
}

// "4 h 10 min" in the UI language
std::wstring Dur(double minutes) {
    int m = (int)std::lround(std::max(0.0, minutes));
    wchar_t b[64];
    if (m >= 60 && m % 60) swprintf_s(b, Tr(L"%d h %d min"), m / 60, m % 60);
    else if (m >= 60) swprintf_s(b, Tr(L"%d h"), m / 60);
    else swprintf_s(b, Tr(L"%d min"), m);
    return b;
}
std::wstring Hm(int minutes) { wchar_t b[16]; swprintf_s(b, L"%02d:%02d", minutes / 60, minutes % 60); return b; }
long long NowMs() { FILETIME f; GetSystemTimeAsFileTime(&f); return (long long)((((ULONGLONG)f.dwHighDateTime << 32) | f.dwLowDateTime) / 10000 - 11644473600000ULL); }
// 0 power, 1 maybe off, 2 off for the half hour that starts at minute m of the day
int HalfState(const dadosmesa::Day& d, int m) {
    int st = 0;
    for (auto& s : d.slots) if (s.start < m + 30 && s.end > m) st = std::max(st, s.maybe ? 1 : 2);
    return st;
}
// one day as 24 hour cells (the owner's grid: aligned columns, a label under every hour, a cell split in halves only
// when the state changes at :30, past hours dimmed, the current one outlined with a tick at the minute)
void HoursGrid(ID2D1DeviceContext* dc, ID2D1SolidColorBrush* br, const dadosmesa::Day& d, float x0, float x1, float y, float ch, bool labels, long long now) {
    const arke::Look& k = AK();
    float gap = 2, cw = (x1 - x0 - 23 * gap) / 24;
    int nowMin = now >= d.startMs && now < d.startMs + 86400000LL ? (int)((now - d.startMs) / 60000) : (now >= d.startMs + 86400000LL ? 1440 : -1);
    auto col = [&](int st, bool past) {
        D2D1_COLOR_F c = st == 2 ? k.danger : st == 1 ? arke::Alpha(k.danger, 0.45f) : k.washStrong;
        if (past) c.a *= 0.4f;
        return c;
    };
    for (int hh = 0; hh < 24; hh++) {
        float x = x0 + hh * (cw + gap);
        int a = HalfState(d, hh * 60), b = HalfState(d, hh * 60 + 30);
        bool past = nowMin >= 0 && (hh + 1) * 60 <= nowMin;
        if (a == b) { br->SetColor(col(a, past)); dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(x, y, x + cw, y + ch), 2, 2), br); }
        else {
            br->SetColor(col(a, past)); dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(x, y, x + cw / 2 - 0.5f, y + ch), 2, 2), br);
            br->SetColor(col(b, past)); dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(x + cw / 2 + 0.5f, y, x + cw, y + ch), 2, 2), br);
        }
        if (nowMin >= hh * 60 && nowMin < (hh + 1) * 60) {
            br->SetColor(k.ink);
            dc->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(x - 1, y - 1, x + cw + 1, y + ch + 1), 3, 3), br, 1.2f);
            float mx = x + cw * (nowMin - hh * 60) / 60.f;
            dc->DrawLine(D2D1::Point2F(mx, y + 1), D2D1::Point2F(mx, y + ch - 1), br, 1.2f);
        }
        if (labels) {
            IDWriteTextFormat* tf = F(8.5f, DWRITE_FONT_WEIGHT_NORMAL, false, DWRITE_TEXT_ALIGNMENT_CENTER);
            if (tf) { wchar_t t[4]; swprintf_s(t, L"%d", hh); br->SetColor(past ? k.subtle : k.muted); dc->DrawText(t, (UINT32)wcslen(t), tf, D2D1::RectF(x - 3, y + ch + 1, x + cw + 3, y + ch + 13), br); }
        }
    }
}
// the outage line: "Outage now until 18:00 · 4 h left" / "Next outage 12:00–18:00 · in 3 h" / none
std::wstring OutageLine(const dadosmesa::Power& p, long long now, bool* off) {
    *off = false;
    for (auto& d : p.days)
        for (auto& s : d.slots) {
            if (s.maybe) continue;
            long long a = d.startMs + s.start * 60000LL, b = d.startMs + s.end * 60000LL;
            // an outage running across midnight continues in the next day's first slot
            for (auto& d2 : p.days) for (auto& s2 : d2.slots) if (!s2.maybe && d2.startMs + s2.start * 60000LL == b) b = d2.startMs + s2.end * 60000LL;
            if (b <= now) continue;
            int endMin = (int)(((b - d.startMs) / 60000) % 1440); if (endMin == 0 && b > a) endMin = 1440;
            wchar_t out[160];
            if (a <= now) { *off = true; swprintf_s(out, Tr(L"Desligamento agora até %ls · ainda %ls"), Hm(endMin).c_str(), Dur((b - now) / 60000.0).c_str()); }
            else swprintf_s(out, Tr(L"Próximo desligamento %ls–%ls · em %ls"), Hm(s.start).c_str(), Hm(endMin).c_str(), Dur((a - now) / 60000.0).c_str());
            return out;
        }
    return p.days.empty() ? L"" : Tr(L"Sem desligamentos previstos");
}

// Outlet switches (12/2026): DELTA 2 AC and the DELTA Lite's two outlets. A click turns one on; turning one off takes
// a second click within 4 s (the chip asks first: the PC runs on the DELTA 2's AC). Each command goes to the
// power-hub server, which logs it as coming from this PC (dadosmesa::SetOutlet).
struct PowerBtn { D2D1_RECT_F r{}; std::wstring sn, key; int on = -1; };
std::vector<PowerBtn> g_powerBtn;
std::wstring g_powerArm;      // "sn|key" waiting for the second click
ULONGLONG g_powerArmAt = 0;
const ULONGLONG ARM_MS = 4000;
void OutletRow(ID2D1DeviceContext* dc, ID2D1SolidColorBrush* br, const dadosmesa::Power& p, float x0, float x1, float y, float hh, bool tight) {
    g_powerBtn.clear();
    const arke::Look& k = AK();
    int n = (int)p.outlets.size();
    if (!n) return;
    float gap = 6, bw = (x1 - x0 - gap * (n - 1)) / n;
    ULONGLONG now = GetTickCount64();
    for (int i = 0; i < n; i++) {
        const auto& o = p.outlets[i];
        D2D1_RECT_F r = D2D1::RectF(x0 + i * (bw + gap), y, x0 + i * (bw + gap) + bw, y + hh);
        bool armed = g_powerArm == o.sn + L"|" + o.key && now - g_powerArmAt < ARM_MS;
        bool on = o.on == 1, unknown = o.on < 0;
        br->SetColor(armed ? arke::Alpha(k.danger, 0.18f) : on ? k.signalWash : k.wash);
        dc->FillRoundedRectangle(D2D1::RoundedRect(r, 8, 8), br);
        if (armed || on) {
            br->SetColor(armed ? arke::Alpha(k.danger, 0.6f) : k.signalLine);
            dc->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(r.left + 0.5f, r.top + 0.5f, r.right - 0.5f, r.bottom - 0.5f), 7.5f, 7.5f), br, 1);
        }
        // state dot: filled = on, ring = off, gray = unknown / station offline, red = the last command failed
        D2D1_POINT_2F c = D2D1::Point2F(r.left + (tight ? 9.f : 12.f), (r.top + r.bottom) / 2);
        D2D1_COLOR_F dot = o.failed || armed ? k.danger : unknown ? k.subtle : on ? k.signal : k.muted;
        br->SetColor(dot);
        if (on && !o.pending) dc->FillEllipse(D2D1::Ellipse(c, 3.5f, 3.5f), br);
        else dc->DrawEllipse(D2D1::Ellipse(c, 3.f, 3.f), br, 1.2f);
        std::wstring t = armed ? Tr(o.kind == L"delta2" ? L"Desliga o PC?" : L"Desligar?") : o.failed ? std::wstring(Tr(L"Erro")) : o.label;
        if (!armed && !o.failed && !tight && o.key == L"ac") t += L" AC";
        if (o.pending && !armed) t += L" …";
        Ellip(dc, br, t, tight ? 10.5f : 11.5f, on || armed ? DWRITE_FONT_WEIGHT_SEMI_BOLD : DWRITE_FONT_WEIGHT_NORMAL,
              D2D1::RectF(c.x + 7, r.top, r.right - 4, r.bottom), armed ? k.danger : unknown ? k.subtle : on ? k.ink : k.muted);
        g_powerBtn.push_back({ r, o.sn, o.key, o.on });
    }
}
// true when the click hit an outlet chip (then it never opens the app)
bool PowerClick(D2D1_POINT_2F p) {
    for (auto& b : g_powerBtn) {
        if (p.x < b.r.left || p.x >= b.r.right || p.y < b.r.top - 2 || p.y >= b.r.bottom + 2) continue;
        if (b.on < 0) return true;  // state unknown (station offline): nothing to do
        std::wstring id = b.sn + L"|" + b.key;
        ULONGLONG now = GetTickCount64();
        if (b.on == 1) {
            if (g_powerArm == id && now - g_powerArmAt < ARM_MS) { g_powerArm.clear(); dadosmesa::SetOutlet(b.sn, b.key, false); }
            else { g_powerArm = id; g_powerArmAt = now; SetTimer(g_timer, 4, (UINT)ARM_MS + 50, nullptr); }  // repaint when it lapses
        } else { g_powerArm.clear(); dadosmesa::SetOutlet(b.sn, b.key, true); }
        return true;
    }
    return false;
}

void PaintPower(ID2D1DeviceContext* dc, ID2D1SolidColorBrush* br, float w, float h) {
    dadosmesa::Power p = dadosmesa::PowerNow();
    g_powerBtn.clear();
    const arke::Look& k = AK();
    std::wstring right = !p.ok ? L"" : p.grid ? Tr(L"Com luz") : Tr(L"Sem luz");
    Header(dc, br, 0xE945, L"Power Hub", right, w);
    if (p.ok && !p.grid) { br->SetColor(k.danger); dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(w - 14 - ui::TextWidth(F(12, DWRITE_FONT_WEIGHT_NORMAL), right) - 9, 22), 3, 3), br); }
    if (!p.configured) { Center(dc, br, Tr(L"Configure o Power Hub em %APPDATA%\\Shell\\powerhub.txt"), D2D1::RectF(14, 40, w - 14, h - 10)); return; }
    if (!p.ok) { Center(dc, br, Tr(L"Sem conexão com o Power Hub"), D2D1::RectF(14, 40, w - 14, h - 10)); return; }
    long long now = NowMs();
    const dadosmesa::Day* today = nullptr; const dadosmesa::Day* tomorrow = nullptr;
    for (auto& d : p.days) { if (now >= d.startMs && now < d.startMs + 86400000LL) today = &d; else if (now < d.startMs && !tomorrow) tomorrow = &d; }
    bool off = false;
    std::wstring outage = OutageLine(p, now, &off);
    bool compact = w < SMALL + 1, large = h > SMALL + 1;
    const bool outs = !p.outlets.empty();  // room for the outlet switches: the rows pack a little tighter
    auto stationRow = [&](const dadosmesa::Station& s, float y, float rowH, bool barBelow) {
        D2D1_COLOR_F ink = s.online ? k.ink : k.subtle;
        wchar_t pct[16]; swprintf_s(pct, L"%.0f%%", s.soc);
        std::wstring hrs = s.online && s.minutes > 0 ? L"≈ " + Dur(s.minutes) : L"—";
        IDWriteTextFormat* tr = F(12.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, false, DWRITE_TEXT_ALIGNMENT_TRAILING);
        IDWriteTextFormat* tm = F(12, DWRITE_FONT_WEIGHT_NORMAL, false, DWRITE_TEXT_ALIGNMENT_TRAILING);
        if (compact) {
            float lh = outs ? 15.f : 16.f, by = outs ? 16.f : 18.f;
            Ellip(dc, br, s.name, 12, DWRITE_FONT_WEIGHT_NORMAL, D2D1::RectF(14, y, w * 0.5f, y + lh), ink);
            if (tm) { br->SetColor(k.muted); dc->DrawText(hrs.c_str(), (UINT32)hrs.size(), tm, D2D1::RectF(w * 0.45f, y, w - 14, y + lh), br); }
            Bar(dc, br, D2D1::RectF(14, y + by, w - 14, y + by + 3), s.soc / 100.f, !s.online ? k.subtle : s.soc < 20 ? k.danger : k.signal);
            return;
        }
        Ellip(dc, br, s.name, 12.5f, DWRITE_FONT_WEIGHT_NORMAL, D2D1::RectF(14, y, 110, y + 18), ink);
        if (tr) { br->SetColor(ink); dc->DrawText(pct, (UINT32)wcslen(pct), tr, D2D1::RectF(w - 150, y, w - 112, y + 18), br); }
        if (tm) { br->SetColor(k.muted); dc->DrawText(hrs.c_str(), (UINT32)hrs.size(), tm, D2D1::RectF(w - 112, y, w - 14, y + 18), br); }
        D2D1_COLOR_F fill = !s.online ? k.subtle : s.soc < 20 ? k.danger : k.signal;
        if (barBelow) Bar(dc, br, D2D1::RectF(14, y + 21, w - 14, y + 25), s.soc / 100.f, fill);
        else Bar(dc, br, D2D1::RectF(112, y + 7, w - 156, y + 11), s.soc / 100.f, fill);
        (void)rowH;
    };
    auto totalRow = [&](float y) {
        Ellip(dc, br, Tr(L"Total aproximado"), 12, DWRITE_FONT_WEIGHT_NORMAL, D2D1::RectF(14, y, w * 0.55f, y + 18), k.muted);
        std::wstring t = p.minutes > 0 ? L"≈ " + Dur(p.minutes) : L"—";
        IDWriteTextFormat* tf = F(13, DWRITE_FONT_WEIGHT_SEMI_BOLD, false, DWRITE_TEXT_ALIGNMENT_TRAILING);
        if (tf) { br->SetColor(k.ink); dc->DrawText(t.c_str(), (UINT32)t.size(), tf, D2D1::RectF(w * 0.4f, y, w - 14, y + 18), br); }
    };
    if (compact) {  // 1 cell: the total big, the outage line, then each station with its hours
        std::wstring t = p.minutes > 0 ? L"≈ " + Dur(p.minutes) : L"—";
        Ellip(dc, br, t, 18, DWRITE_FONT_WEIGHT_SEMI_BOLD, D2D1::RectF(14, 36, w - 14, 60), k.ink);
        Ellip(dc, br, outage, 10.5f, DWRITE_FONT_WEIGHT_NORMAL, D2D1::RectF(14, 60, w - 14, 76), off ? k.danger : k.muted);
        float y = outs ? 80.f : 82.f;
        float bottom = outs ? h - 28 : h - 4, pitch = outs ? 21.f : 27.f;
        for (auto& s : p.st) { if (y + 20 > bottom) break; stationRow(s, y, pitch, true); y += pitch; }
        if (outs) OutletRow(dc, br, p, 14, w - 14, h - 25, 18, true);
        return;
    }
    if (!large) {  // 2 cells: the stations (bar, %, hours), the total, today's 24 hours
        float y = outs ? 36.f : 38.f, pitch = outs ? 18.f : 20.f;
        for (int i = 0; i < (int)p.st.size() && i < 3; i++, y += pitch) stationRow(p.st[i], y, pitch, false);
        totalRow(y + (outs ? 1.f : 2.f));
        float gy = outs ? h - 30 : h - 34;
        if (outs) OutletRow(dc, br, p, 14, w - 14, y + 23, 18, false);
        if (today) HoursGrid(dc, br, *today, 14, w - 14, gy, 11, true, now);
        else Ellip(dc, br, outage, 11, DWRITE_FONT_WEIGHT_NORMAL, D2D1::RectF(14, gy, w - 14, gy + 18), k.muted);
        return;
    }
    // 4 cells: the outage line, the stations with bars, the total, today and tomorrow (each hour labelled)
    if (!outage.empty()) {
        D2D1_RECT_F card = D2D1::RectF(14, 38, w - 14, 64);
        br->SetColor(off ? arke::Alpha(k.danger, 0.16f) : k.wash);
        dc->FillRoundedRectangle(D2D1::RoundedRect(card, 8, 8), br);
        Ellip(dc, br, outage, 12, DWRITE_FONT_WEIGHT_NORMAL, D2D1::RectF(24, 38, w - 24, 64), off ? k.ink : k.muted);
    }
    float y = 74;
    for (int i = 0; i < (int)p.st.size() && i < 3; i++, y += 32) stationRow(p.st[i], y, 32, true);
    totalRow(y + 2);
    y += 30;
    IDWriteTextFormat* lf = F(11, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    auto dayBlock = [&](const dadosmesa::Day* d, const wchar_t* name, float yy) {
        if (!d) return;
        std::wstring t = Tr(name);
        if (!p.group.empty()) { wchar_t g[64]; swprintf_s(g, Tr(L"fila %ls"), p.group.c_str()); t += L" · "; t += g; }
        if (lf) { br->SetColor(k.muted); dc->DrawText(t.c_str(), (UINT32)t.size(), lf, D2D1::RectF(14, yy, w - 14, yy + 14), br); }
        HoursGrid(dc, br, *d, 14, w - 14, yy + 17, 12, true, now);
    };
    dayBlock(today, L"Hoje", y);
    dayBlock(tomorrow, L"Amanhã", y + 46);
    if (outs) OutletRow(dc, br, p, 14, w - 14, h - 42, 26, false);
}

// ================= Гарт (12/2026): the owner's training app — next workout, the week, today's food, the weight trend
std::wstring GartKg(float v, bool sign = false) {
    wchar_t b[32]; swprintf_s(b, sign ? L"%+.1f" : L"%.1f", v);
    std::wstring s = b;
    if (idioma::DecimalComma()) for (auto& c : s) if (c == L'.') c = L',';
    if (sign && v < 0) s[0] = L'\u2212';  // a real minus
    return s;
}
std::wstring GartWhen(const dadosmesa::Gart& g) {
    if (g.open) return Tr(L"Treino em andamento");
    if (g.daysAhead < 0) return Tr(L"Sem treinos marcados");
    std::wstring day = g.daysAhead == 0 ? std::wstring(Tr(L"Hoje")) : g.daysAhead == 1 ? std::wstring(Tr(L"Amanhã")) : idioma::Cap(idioma::DayName((g.nextWd + 1) % 7));
    if (g.time.empty()) return day;
    wchar_t b[128];
    if (g.daysAhead == 0) swprintf_s(b, Tr(L"Hoje às %ls"), g.time.c_str());
    else if (g.daysAhead == 1) swprintf_s(b, Tr(L"Amanhã às %ls"), g.time.c_str());
    else swprintf_s(b, Tr(L"%ls às %ls"), day.c_str(), g.time.c_str());
    return b;
}
// the week, Monday first: done = accent square, planned = ring (red when it is already past), rest = a dot; today outlined
void GartWeek(ID2D1DeviceContext* dc, ID2D1SolidColorBrush* br, const dadosmesa::Gart& g, float x0, float x1, float y, float sz, bool labels) {
    const arke::Look& k = AK();
    float gap = 6, cw = (x1 - x0 - 6 * gap) / 7;
    sz = std::min(sz, cw);
    IDWriteTextFormat* tf = labels ? F(10, DWRITE_FONT_WEIGHT_NORMAL, false, DWRITE_TEXT_ALIGNMENT_CENTER) : nullptr;
    for (int i = 0; i < 7; i++) {
        float cx = x0 + i * (cw + gap) + cw / 2, by = y;
        if (tf) {
            std::wstring d = idioma::DayName((i + 1) % 7, 2);
            br->SetColor(i == g.todayWd ? k.ink : k.muted);
            dc->DrawText(d.c_str(), (UINT32)d.size(), tf, D2D1::RectF(cx - cw / 2 - 3, y, cx + cw / 2 + 3, y + 13), br);
            by = y + 15;
        }
        D2D1_RECT_F b = D2D1::RectF(cx - sz / 2, by, cx + sz / 2, by + sz);
        float r = std::min(5.f, sz / 3);
        if (g.done[i]) { br->SetColor(k.signal); dc->FillRoundedRectangle(D2D1::RoundedRect(b, r, r), br); }
        else if (g.planned[i]) {
            br->SetColor(i < g.todayWd ? arke::Alpha(k.danger, 0.7f) : k.lineStrong);
            dc->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(b.left + 0.75f, b.top + 0.75f, b.right - 0.75f, b.bottom - 0.75f), r, r), br, 1.5f);
        } else { br->SetColor(k.washStrong); dc->FillEllipse(D2D1::Ellipse(D2D1::Point2F(cx, (b.top + b.bottom) / 2), 2, 2), br); }
        if (i == g.todayWd) {
            br->SetColor(k.ink);
            dc->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(b.left - 2.5f, b.top - 2.5f, b.right + 2.5f, b.bottom + 2.5f), r + 2, r + 2), br, 1.2f);
        }
    }
}
// a labelled amount with its bar ("Калорії   1 250 / 1 900"); over 105 % the bar turns red
void GartAmount(ID2D1DeviceContext* dc, ID2D1SolidColorBrush* br, const wchar_t* label, float v, float target, const wchar_t* unit, float x0, float x1, float y, bool compact) {
    const arke::Look& k = AK();
    wchar_t b[64];
    if (target > 0) swprintf_s(b, L"%.0f / %.0f %ls", v, target, unit); else swprintf_s(b, L"%.0f %ls", v, unit);
    if (compact) {
        std::wstring t = std::wstring(label) + L"  " + b;
        Ellip(dc, br, t, 11, DWRITE_FONT_WEIGHT_NORMAL, D2D1::RectF(x0, y, x1, y + 15), k.muted);
    } else {
        Ellip(dc, br, label, 11.5f, DWRITE_FONT_WEIGHT_NORMAL, D2D1::RectF(x0, y, x0 + (x1 - x0) * 0.45f, y + 16), k.muted);
        IDWriteTextFormat* tf = F(12, DWRITE_FONT_WEIGHT_SEMI_BOLD, false, DWRITE_TEXT_ALIGNMENT_TRAILING);
        if (tf) { tf->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER); br->SetColor(k.ink); dc->DrawText(b, (UINT32)wcslen(b), tf, D2D1::RectF(x0 + (x1 - x0) * 0.3f, y, x1, y + 16), br); }
    }
    float f = target > 0 ? v / target : 0;
    Bar(dc, br, D2D1::RectF(x0, y + (compact ? 17.f : 19.f), x1, y + (compact ? 20.f : 23.f)), f, f > 1.05f ? k.danger : k.signal);
}
void GartSpark(ID2D1DeviceContext* dc, ID2D1SolidColorBrush* br, const std::vector<float>& v, D2D1_RECT_F r) {
    if (v.size() < 2) return;
    const arke::Look& k = AK();
    float lo = *std::min_element(v.begin(), v.end()), hi = *std::max_element(v.begin(), v.end());
    float mid = (lo + hi) / 2, span = std::max(hi - lo, 1.0f);  // at least 1 kg of range: a flat line stays flat
    lo = mid - span / 2; hi = mid + span / 2;
    ID2D1Factory* fac = nullptr; dc->GetFactory(&fac);
    ID2D1PathGeometry* g = nullptr; if (fac) fac->CreatePathGeometry(&g);
    if (g) {
        ID2D1GeometrySink* s = nullptr; g->Open(&s);
        for (size_t i = 0; i < v.size(); i++) {
            D2D1_POINT_2F p = D2D1::Point2F(r.left + (r.right - r.left) * i / (v.size() - 1), r.bottom - (r.bottom - r.top) * (v[i] - lo) / (hi - lo));
            if (!i) s->BeginFigure(p, D2D1_FIGURE_BEGIN_HOLLOW); else s->AddLine(p);
        }
        s->EndFigure(D2D1_FIGURE_END_OPEN); s->Close(); s->Release();
        br->SetColor(k.signal);
        dc->DrawGeometry(g, br, 1.6f);
        g->Release();
    }
    if (fac) fac->Release();
}

void PaintGart(ID2D1DeviceContext* dc, ID2D1SolidColorBrush* br, float w, float h) {
    dadosmesa::Gart g = dadosmesa::GartNow();
    const arke::Look& k = AK();
    bool compact = w < SMALL + 1, large = h > SMALL + 1;
    std::wstring right;
    if (g.ok && g.weeks > 0 && !compact) {
        wchar_t b[64]; swprintf_s(b, Tr(L"Semana %d de %d"), g.week, g.weeks);
        right = g.easy ? std::wstring(Tr(L"Semana leve")) : std::wstring(b);
    }
    Header(dc, br, 0xE95E, L"Гарт", right, w);
    if (!g.ok) {
        const wchar_t* why = g.error == L"none" ? Tr(L"Гарт não encontrado neste PC") : g.error == L"profile" ? Tr(L"Abra o Гарт e preencha o perfil")
                           : g.error.empty() ? L"…" : Tr(L"Não foi possível ler os dados do Гарт");
        Center(dc, br, why, D2D1::RectF(14, 40, w - 14, h - 10));
        return;
    }
    std::wstring when = g.doneToday && !g.open && g.daysAhead != 0 ? std::wstring(Tr(L"Feito hoje")) + L" · " + GartWhen(g) : GartWhen(g);
    D2D1_COLOR_F whenC = g.open || g.daysAhead == 0 ? k.signal : k.muted;
    int doneN = 0, planN = 0; for (int i = 0; i < 7; i++) { doneN += g.done[i]; planN += g.planned[i]; }
    wchar_t wk[64]; swprintf_s(wk, Tr(L"%d de %d treinos"), doneN, planN);
    std::wstring weight, kgNow, perWeek;
    if (g.trendKg > 0) {
        kgNow = GartKg(g.trendKg) + L" " + Tr(L"kg");
        if (g.hasWeek) { wchar_t b[96]; swprintf_s(b, Tr(L"%ls kg por semana"), GartKg(g.trend7, true).c_str()); perWeek = b; }
        weight = perWeek.empty() ? kgNow : kgNow + L" · " + perWeek;
    }
    if (compact) {  // 1 cell: the next workout, the week, calories
        Ellip(dc, br, g.next.empty() ? Tr(L"Sem treinos marcados") : g.next, 13.5f, DWRITE_FONT_WEIGHT_SEMI_BOLD, D2D1::RectF(14, 36, w - 14, 56), k.ink);
        Ellip(dc, br, GartWhen(g), 11.5f, DWRITE_FONT_WEIGHT_NORMAL, D2D1::RectF(14, 55, w - 14, 71), whenC);
        GartWeek(dc, br, g, 16, w - 16, 84, 13, false);
        GartAmount(dc, br, Tr(L"kcal"), g.kcal, g.kcalT, L"", 14, w - 14, 110, true);
        GartAmount(dc, br, Tr(L"Proteína"), g.protein, g.proteinT, Tr(L"g"), 14, w - 14, 138, true);
        return;
    }
    if (!large) {  // 2 cells: next workout and the week on the left, food and weight on the right
        float mid = w / 2;
        Ellip(dc, br, g.next.empty() ? Tr(L"Sem treinos marcados") : g.next, 15, DWRITE_FONT_WEIGHT_SEMI_BOLD, D2D1::RectF(14, 38, mid - 8, 60), k.ink);
        Ellip(dc, br, when, 11.5f, DWRITE_FONT_WEIGHT_NORMAL, D2D1::RectF(14, 60, mid - 8, 76), whenC);
        if (g.exercises > 0) { wchar_t b[48]; swprintf_s(b, Tr(L"Exercícios: %d"), g.exercises); Ellip(dc, br, b, 11, DWRITE_FONT_WEIGHT_NORMAL, D2D1::RectF(14, 76, mid - 8, 92), k.subtle); }
        GartWeek(dc, br, g, 14, mid - 10, 108, 16, true);
        br->SetColor(k.line); dc->DrawLine(D2D1::Point2F(mid, 40), D2D1::Point2F(mid, h - 16), br, 1);
        float x0 = mid + 12, x1 = w - 14;
        GartAmount(dc, br, Tr(L"Calorias"), g.kcal, g.kcalT, Tr(L"kcal"), x0, x1, 38, false);
        GartAmount(dc, br, Tr(L"Proteína"), g.protein, g.proteinT, Tr(L"g"), x0, x1, 72, false);
        Ellip(dc, br, Tr(L"Peso"), 11.5f, DWRITE_FONT_WEIGHT_NORMAL, D2D1::RectF(x0, 106, x0 + (x1 - x0) * 0.45f, 122), k.muted);
        if (kgNow.empty()) Ellip(dc, br, Tr(L"Sem pesagens"), 11.5f, DWRITE_FONT_WEIGHT_NORMAL, D2D1::RectF(x0, 124, x1, 140), k.subtle);
        else {
            IDWriteTextFormat* tf = F(12, DWRITE_FONT_WEIGHT_SEMI_BOLD, false, DWRITE_TEXT_ALIGNMENT_TRAILING);
            if (tf) { tf->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER); br->SetColor(k.ink); dc->DrawText(kgNow.c_str(), (UINT32)kgNow.size(), tf, D2D1::RectF(x0, 106, x1, 122), br); }
            if (!perWeek.empty()) Ellip(dc, br, perWeek, 11, DWRITE_FONT_WEIGHT_NORMAL, D2D1::RectF(x0, 124, x1, 140), k.muted);
        }
        return;
    }
    // 4 cells: the next workout in a card, the week with its days, today's food, the weight with a 30-day line
    D2D1_RECT_F card = D2D1::RectF(14, 40, w - 14, 100);
    br->SetColor(g.open ? k.signalWash : k.wash);
    dc->FillRoundedRectangle(D2D1::RoundedRect(card, 8, 8), br);
    Ellip(dc, br, g.next.empty() ? Tr(L"Sem treinos marcados") : g.next, 16, DWRITE_FONT_WEIGHT_SEMI_BOLD, D2D1::RectF(26, 48, w - 110, 72), k.ink);
    Ellip(dc, br, when, 12, DWRITE_FONT_WEIGHT_NORMAL, D2D1::RectF(26, 72, w - 26, 92), whenC);
    if (g.exercises > 0) {
        wchar_t b[48]; swprintf_s(b, Tr(L"Exercícios: %d"), g.exercises);
        IDWriteTextFormat* tf = F(11.5f, DWRITE_FONT_WEIGHT_NORMAL, false, DWRITE_TEXT_ALIGNMENT_TRAILING);
        if (tf) { tf->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER); br->SetColor(k.muted); dc->DrawText(b, (UINT32)wcslen(b), tf, D2D1::RectF(w - 140, 48, w - 26, 72), br); }
    }
    IDWriteTextFormat* lf = F(11, DWRITE_FONT_WEIGHT_SEMI_BOLD);
    IDWriteTextFormat* rf = F(11, DWRITE_FONT_WEIGHT_NORMAL, false, DWRITE_TEXT_ALIGNMENT_TRAILING);
    auto section = [&](const wchar_t* name, const std::wstring& rt, float y) {
        if (lf) { br->SetColor(k.muted); dc->DrawText(name, (UINT32)wcslen(name), lf, D2D1::RectF(14, y, w - 14, y + 14), br); }
        if (rf && !rt.empty()) { br->SetColor(k.muted); dc->DrawText(rt.c_str(), (UINT32)rt.size(), rf, D2D1::RectF(w * 0.4f, y, w - 14, y + 14), br); }
    };
    wchar_t tot[64] = L""; if (g.total > 0) swprintf_s(tot, Tr(L"%ls · total %d"), wk, g.total);
    section(Tr(L"Esta semana"), g.total > 0 ? tot : wk, 112);
    GartWeek(dc, br, g, 14, w - 14, 130, 20, true);
    section(Tr(L"Comida hoje"), L"", 184);
    GartAmount(dc, br, Tr(L"Calorias"), g.kcal, g.kcalT, Tr(L"kcal"), 14, w - 14, 200, false);
    GartAmount(dc, br, Tr(L"Proteína"), g.protein, g.proteinT, Tr(L"g"), 14, w - 14, 232, false);
    section(Tr(L"Peso"), weight, 270);
    if (g.trend.size() >= 2) GartSpark(dc, br, g.trend, D2D1::RectF(16, 292, w - 16, h - 18));
    else {  // one weigh-in is not a line yet
        std::wstring s = Tr(L"Sem pesagens");
        if (g.lastDay.size() >= 10) {
            wchar_t b[96]; std::wstring dm = g.lastDay.substr(8, 2) + L"." + g.lastDay.substr(5, 2);
            swprintf_s(b, Tr(L"Pesagem de %ls · o gráfico aparece após algumas"), dm.c_str()); s = b;
        }
        Ellip(dc, br, s, 11.5f, DWRITE_FONT_WEIGHT_NORMAL, D2D1::RectF(14, 292, w - 14, 310), k.subtle);
    }
}

// qBittorrent without its Web UI: the speed from its tray tooltip ("DL speed: 1.2 MiB/s ..." in its language)
std::wstring QbitTipSpeed() {
    static std::map<HWND, bool> isQb;
    for (auto& t : tray::icons) {
        if (!t.hwnd) continue;
        auto it = isQb.find(t.hwnd);
        if (it == isQb.end()) {
            bool q = false; DWORD pid = 0; GetWindowThreadProcessId(t.hwnd, &pid);
            if (HANDLE ph = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid)) {
                wchar_t p[MAX_PATH]; DWORD n = MAX_PATH;
                if (QueryFullProcessImageNameW(ph, 0, p, &n)) { std::wstring s = p; for (auto& c : s) c = towlower(c); q = s.find(L"qbittorrent") != std::wstring::npos; }
                CloseHandle(ph);
            }
            if (isQb.size() > 64) isQb.clear();
            it = isQb.emplace(t.hwnd, q).first;
        }
        if (!it->second) continue;
        std::wstring line = t.tip.substr(0, t.tip.find(L'\n'));
        size_t c = line.find(L':');
        if (c == std::wstring::npos) return L"";
        std::wstring v = line.substr(c + 1);
        while (!v.empty() && iswspace(v.front())) v.erase(0, 1);
        if (v.empty() || v[0] == L'0' && (v.size() == 1 || !iswdigit(v[1]) && v[1] != L',' && v[1] != L'.')) return L"";  // idle
        return v;
    }
    return L"";
}

void PaintDownloads(ID2D1DeviceContext* dc, ID2D1SolidColorBrush* br, float w, float h) {
    auto d = dadosmesa::DownloadsNow();
    const arke::Look& k = AK();
    bool qbApi = false;
    for (auto& x : d) if (x.app == L"qBittorrent") qbApi = true;
    if (!qbApi) {
        std::wstring sp = QbitTipSpeed();
        if (!sp.empty()) { dadosmesa::Down q; q.app = L"qBittorrent"; q.name = L"↓ " + sp; d.insert(d.begin(), q); }
    }
    wchar_t cnt[16] = {}; if (!d.empty()) swprintf_s(cnt, L"%zu", d.size());
    Header(dc, br, 0xE896, Tr(L"Downloads"), cnt, w);
    if (d.empty()) { Center(dc, br, Tr(L"Nenhum download em andamento"), D2D1::RectF(14, 40, w - 14, h - 10)); return; }
    bool compact = w < SMALL + 1;
    float rowH = compact ? 40.f : 42.f;
    int rows = std::max(1, (int)((h - 44) / rowH));
    float y = 42;
    for (int i = 0; i < (int)d.size() && i < rows; i++, y += rowH) {
        auto& x = d[i];
        std::wstring right = x.speed > 0 ? Rate(x.speed) : L"";
        if (x.progress >= 0) { wchar_t b[16]; swprintf_s(b, L"%.0f%%", x.progress * 100); right = compact ? std::wstring(b) : (right.empty() ? std::wstring(b) : std::wstring(b) + L"  " + right); }
        float rw = compact ? 44.f : 140.f;
        IDWriteTextFormat* tf = F(12, DWRITE_FONT_WEIGHT_NORMAL, false, DWRITE_TEXT_ALIGNMENT_TRAILING);
        if (tf) { tf->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER); br->SetColor(k.muted); dc->DrawText(right.c_str(), (UINT32)right.size(), tf, D2D1::RectF(w - 14 - rw, y, w - 14, y + 18), br); }
        std::wstring label = compact ? x.name : x.app + L"  ·  " + x.name;
        Ellip(dc, br, label, 12.5f, DWRITE_FONT_WEIGHT_NORMAL, D2D1::RectF(14, y, w - 20 - rw, y + 18), k.ink);
        if (x.progress >= 0) Bar(dc, br, D2D1::RectF(14, y + 22, w - 14, y + 27), x.progress, k.signal);
        else { br->SetColor(k.line); dc->FillRectangle(D2D1::RectF(14, y + 24, w - 14, y + 25), br); }
    }
}

void Paint(Widget& wd) {
    if (!wd.on || !wd.wnd) return;
    float sc = ui::Scale(wd.wnd);
    int wpx = (int)std::lround(wd.w * sc), hpx = (int)std::lround(wd.h * sc);
    auto* dc = ui::GpuBegin(wd.s, wpx, hpx, sc);
    if (!dc) return;
    ID2D1SolidColorBrush* br = nullptr;
    dc->CreateSolidColorBrush(WHITE, &br);
    ID2D1StrokeStyle* st = RoundCaps(dc);
    std::wstring est = ui::IconStyle();  // Tahoe/Golden Gate: Aparência > Estilo de ícones e widgets (Escuro "Auto" incluído)
    // Só há vidro de verdade com o backdrop ligado e sem "Reduzir transparência": com ela a tinta vira cor sólida
    // (AdjustAlpha = 1) e o vidro claro do Transparente saía BRANCO, com o conteúdo branco por cima: só sobravam o
    // ponteiro laranja dos segundos e o vermelho do calendário (prints do Discord, 19/11/2026). Aí o widget volta
    // ao desenho normal do tema claro/escuro.
    g_vidroWidgets = (est == L"transparente" || est == L"tingido") && wd.glass && !backdrop::Current().reduce;
    bool dark = g_dark || g_vidroWidgets;  // vidro: o conteúdo em branco, como no modo escuro
    if (br && g_vidroWidgets && !g_dark && est == L"transparente") {
        // vidro claro sobre papel de parede claro (e a tinta do vidro no 0): o branco some. Uma sombra fixa, fora do
        // ajuste da tinta, mantém o conteúdo legível
        br->SetColor(C(0, 0, 0, 0.16f));
        dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(0, 0, wd.w, wd.h), WidgetRadius(), WidgetRadius()), br);
    }
    if (br && ui::ArkeUI()) {  // Arke: a solid surface (the glass behind only shows at the antialiased corner)
        br->SetColor(AK().surface);
        dc->FillRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(0, 0, wd.w, wd.h), WidgetRadius(), WidgetRadius()), br);
    }
    if (br) {
        switch (wd.kind) {
        case K_WORLD: PaintWorld(dc, br, st, wd.w, wd.h, dark); break;
        case K_WEATHER: PaintWeather(dc, br, wd.w, wd.h, dark); break;
        case K_CLOCK: PaintClock(dc, br, st, wd.w, wd.h, dark); break;
        case K_CALENDAR: PaintCalendar(dc, br, wd.w, wd.h, dark); break;
        case K_SUN: PaintSun(dc, br, st, wd.w, wd.h, dark); break;
        case K_MEDIA: PaintMedia(dc, br, wd.w, wd.h); break;
        case K_POWER: PaintPower(dc, br, wd.w, wd.h); break;
        case K_DOWN: PaintDownloads(dc, br, wd.w, wd.h); break;
        case K_GART: PaintGart(dc, br, wd.w, wd.h); break;
        }
        if (&wd == g_gripHot || &wd == g_resize) {  // the resize corner: two short diagonal strokes
            br->SetColor(ui::K().muted);
            dc->DrawLine(D2D1::Point2F(6, wd.h - 14), D2D1::Point2F(14, wd.h - 6), br, 1.4f, st);
            dc->DrawLine(D2D1::Point2F(6, wd.h - 9), D2D1::Point2F(9, wd.h - 6), br, 1.4f, st);
        }
        if (ui::ArkeUI()) {  // Arke: a hairline edge on the solid surface
            br->SetColor(AK().line);
            dc->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(0.5f, 0.5f, wd.w - 0.5f, wd.h - 0.5f), WidgetRadius() - 0.5f, WidgetRadius() - 0.5f), br, 1);
        } else
        if (liquid::On()) liquid::Rim(dc, D2D1::RectF(0, 0, wd.w, wd.h), WidgetRadius(), dark, 0.9f);  // Tahoe: contorno especular
        else if (dark) {  // borda clarinha do vidro
            br->SetColor(C(1, 1, 1, 0.10f));
            dc->DrawRoundedRectangle(D2D1::RoundedRect(D2D1::RectF(0.5f, 0.5f, wd.w - 0.5f, wd.h - 0.5f), WidgetRadius() - 0.5f, WidgetRadius() - 0.5f), br, 1);
        }
        br->Release();
    }
    if (st) st->Release();
    ui::GpuEnd(wd.s);
    D2D1_COLOR_F tint = dark ? C(0.10f, 0.10f, 0.11f, 0.38f)
                      : wd.kind == K_CLOCK ? C(0.96f, 0.95f, 1.0f, 0.30f) : C(1, 1, 1, 0);
    if (g_vidroWidgets) {  // vidro claro (Transparente) ou na cor de destaque (Tingido), o papel de parede aparece
        if (est == L"tingido") { D2D1_COLOR_F a = ui::Accent(); tint = C(a.r, a.g, a.b, 0.42f); }
        else tint = C(1, 1, 1, g_dark ? 0.12f : 0.22f);
    }
    if (ui::ArkeUI()) { tint = AK().surface; tint.a = 1; }  // Arke: a solid surface, no glass
    if (wd.glass) backdrop::Set(wd.back, (float)wpx, (float)hpx, WidgetRadius() * sc, tint);
}

void PaintAll() { for (auto& w : g_w) Paint(w); }

// a janela mais alta da área de trabalho (Progman / WorkerW): os widgets ficam logo acima dela
HWND DesktopTop() {
    for (HWND w = GetTopWindow(nullptr); w; w = GetWindow(w, GW_HWNDNEXT)) {
        wchar_t c[32] = {}; GetClassNameW(w, c, 32);
        if (mesa::IsDeskClass(c) && IsWindowVisible(w)) return w;
    }
    return nullptr;
}
bool IsOurs(HWND h) { if (h && h == g_ghost) return true; for (auto& w : g_w) if (w.wnd == h || w.back == h) return true; return false; }

void PlaceAtDesktop(Widget& wd) {
    HWND desk = DesktopTop();
    HWND above = desk ? GetWindow(desk, GW_HWNDPREV) : nullptr;
    while (above && IsOurs(above)) above = GetWindow(above, GW_HWNDPREV);  // acima dos outros widgets também
    g_placing = true;
    SetWindowPos(wd.wnd, above ? above : HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    SetWindowPos(wd.back, wd.wnd, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    g_placing = false;
}
// alguém (o Explorer, "mostrar a mesa") pôs a mesa por cima dos widgets?
bool BelowDesktop(const Widget& wd) {
    for (HWND w = GetTopWindow(nullptr); w; w = GetWindow(w, GW_HWNDNEXT)) {
        if (w == wd.wnd) return false;
        wchar_t c[32] = {}; GetClassNameW(w, c, 32);
        if (mesa::IsDeskClass(c) && IsWindowVisible(w)) return true;
    }
    return false;
}

// ---------------------------------------------------------------- grade
// Como no Mac: os widgets se encaixam em casas de 170 pt com 16 pt entre elas, contadas a partir do canto
// superior direito da tela (o médio ocupa duas casas). Arrastando, uma sombra mostra a casa livre mais perto
// e desliza até ela; ao soltar, o widget vai para a casa com a mola do sistema.
const float PITCH = SMALL + GAP;
const float SPRING_RESPONSE = 0.40f, SPRING_DAMPING = 0.86f;
const UINT WM_WG_FRAME = WM_APP + 61;

struct Grid { float left, top, right, bottom, sc; };
Grid GridNow(HWND h) {
    MONITORINFO mi{ sizeof(mi) };
    GetMonitorInfoW(MonitorFromPoint({ 0, 0 }, MONITOR_DEFAULTTOPRIMARY), &mi);
    float sc = ui::Scale(h);
    RECT r = shell::WorkAreaFor(MonitorFromPoint({ 0, 0 }, MONITOR_DEFAULTTOPRIMARY));  // a do Shell (issue #1)
    return { r.left / sc, r.top / sc, r.right / sc, r.bottom / sc, sc };
}
int Cols(const Widget& w) { return w.w > SMALL + 1 ? 2 : 1; }
int Rows(const Widget& w) { return w.h > SMALL + 1 ? 2 : 1; }  // o grande ocupa 2 × 2 casas
// issue #47: as colunas contadas da direita com o passo fixo deixavam sobrar até quase uma casa inteira na esquerda,
// e nenhum widget ia até a borda esquerda. O passo na horizontal agora se estica um pouco (as colunas cobrem a largura
// toda, de margem a margem): a última coluna fica rente à margem esquerda. Os índices das casas não mudam.
int Colunas(const Grid& g) { return std::max(1, (int)std::floor((g.right - g.left - 2 * MARGIN - SMALL) / PITCH) + 1); }
float PassoX(const Grid& g) { int n = Colunas(g); return n > 1 ? (g.right - g.left - 2 * MARGIN - SMALL) / (n - 1) : PITCH; }
int MaxRc(const Grid& g, const Widget& w) { return std::max(0, Colunas(g) - Cols(w)); }
int MaxRow(const Grid& g, const Widget& w) { return std::max(0, (int)std::floor((g.bottom - g.top - 2 * MARGIN - w.h) / PITCH)); }
POINT CellPx(const Grid& g, const Widget& w, int rc, int row) {  // rc: casa da borda direita do widget, contando da direita
    float x = g.right - MARGIN - w.w - rc * PassoX(g), y = g.top + MARGIN + row * PITCH;
    return { (LONG)std::lround(x * g.sc), (LONG)std::lround(y * g.sc) };
}
bool Overlaps(const Widget& w, int rc, int row) {
    int a0 = rc, a1 = rc + Cols(w) - 1, r0 = row, r1 = row + Rows(w) - 1;
    for (auto& o : g_w) {
        if (&o == &w || !o.on || o.rc < 0) continue;
        int b0 = o.rc, b1 = o.rc + Cols(o) - 1, s0 = o.row, s1 = o.row + Rows(o) - 1;
        if (a0 <= b1 && b0 <= a1 && r0 <= s1 && s0 <= r1) return true;
    }
    return false;
}
// a casa livre mais perto de px (canto superior esquerdo do widget, em px)
void Nearest(const Grid& g, const Widget& w, POINT px, int& rc, int& row) {
    double best = 1e300; rc = 0; row = 0;
    for (int r = 0; r <= MaxRow(g, w); r++)
        for (int c = 0; c <= MaxRc(g, w); c++) {
            if (Overlaps(w, c, r)) continue;
            POINT p = CellPx(g, w, c, r);
            double dx = p.x - px.x, dy = p.y - px.y, d = dx * dx + dy * dy;
            if (d < best) { best = d; rc = c; row = r; }
        }
}
void DefaultCell(const Widget& wd, int& rc, int& row) {
    switch (wd.kind) {
    case K_WEATHER: rc = 0; row = 0; break;
    case K_WORLD: rc = 2; row = 0; break;
    case K_CLOCK: rc = 1; row = 1; break;
    case K_CALENDAR: rc = 0; row = 1; break;
    case K_SUN: rc = 2; row = 1; break;
    case K_MEDIA: rc = 0; row = 2; break;
    case K_DOWN: rc = 2; row = 2; break;
    case K_POWER: rc = 0; row = 3; break;
    case K_GART: rc = 2; row = 3; break;
    }
}

void MoveWin(Widget& w, int x, int y) {
    g_placing = true;
    HDWP d = BeginDeferWindowPos(2);
    if (d) d = DeferWindowPos(d, w.back, nullptr, x, y, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
    if (d) d = DeferWindowPos(d, w.wnd, nullptr, x, y, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
    if (d) EndDeferWindowPos(d);
    g_placing = false;
}

// animações de encaixe
struct Move { Widget* w; POINT from, to; double t0; };
std::vector<Move> g_moves;
// sombra da casa de destino enquanto arrasta
ui::Surface g_ghostS;
double g_gx, g_gy, g_lastFrame; POINT g_ghostTo; int g_targetRc = -1, g_targetRow = -1;

void Animate(bool on) { ui::FrameClock(g_timer, WM_WG_FRAME, on); g_lastFrame = anim::Now(); }

void AnimateTo(Widget& w, POINT to) {
    RECT r; GetWindowRect(w.wnd, &r);
    g_moves.erase(std::remove_if(g_moves.begin(), g_moves.end(), [&](const Move& m) { return m.w == &w; }), g_moves.end());
    if (r.left == to.x && r.top == to.y) return;
    g_moves.push_back({ &w, { r.left, r.top }, to, anim::Now() });
    Animate(true);
}

void PaintGhost(const Widget& w) {
    float sc = ui::Scale(w.wnd);
    int wpx = (int)std::lround(w.w * sc), hpx = (int)std::lround(w.h * sc);
    auto* rt = ui::Begin(g_ghostS, wpx, hpx, sc);
    if (!rt) return;
    rt->Clear(D2D1::ColorF(0, 0, 0, 0));
    ID2D1SolidColorBrush* br = nullptr;
    rt->CreateSolidColorBrush(C(1, 1, 1, g_dark ? 0.10f : 0.22f), &br);
    if (br) {
        auto rr = D2D1::RoundedRect(D2D1::RectF(1, 1, w.w - 1, w.h - 1), WidgetRadius() - 1, WidgetRadius() - 1);
        rt->FillRoundedRectangle(rr, br);
        br->SetColor(C(1, 1, 1, g_dark ? 0.30f : 0.55f));
        rt->DrawRoundedRectangle(rr, br, 1.5f);
        br->Release();
    }
    ui::End(g_ghostS, true, { (LONG)g_gx, (LONG)g_gy });
}

void Frame() {
    double now = anim::Now();
    static float dur = anim::SpringDuration(SPRING_RESPONSE, SPRING_DAMPING);
    for (size_t i = 0; i < g_moves.size();) {
        auto& m = g_moves[i];
        float t = (float)((now - m.t0) / 1000.0);
        if (t >= dur) { MoveWin(*m.w, m.to.x, m.to.y); g_moves.erase(g_moves.begin() + i); continue; }
        float p = anim::Spring(t, SPRING_RESPONSE, SPRING_DAMPING);
        MoveWin(*m.w, (int)std::lround(m.from.x + (m.to.x - m.from.x) * p), (int)std::lround(m.from.y + (m.to.y - m.from.y) * p));
        i++;
    }
    if (g_ghost && IsWindowVisible(g_ghost)) {  // a sombra segue a casa de destino, suave (sem degrau)
        double dt = std::min(50.0, now - g_lastFrame), k = 1 - std::exp(-dt / 55.0);
        g_gx += (g_ghostTo.x - g_gx) * k; g_gy += (g_ghostTo.y - g_gy) * k;
        SetWindowPos(g_ghost, nullptr, (int)std::lround(g_gx), (int)std::lround(g_gy), 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
        if (!g_dragging && std::fabs(g_ghostTo.x - g_gx) < 0.5 && std::fabs(g_ghostTo.y - g_gy) < 0.5 && g_moves.empty()) ShowWindow(g_ghost, SW_HIDE);
    }
    g_lastFrame = now;
    if (g_moves.empty() && !g_dragging && !(g_ghost && IsWindowVisible(g_ghost))) Animate(false);
}

void SaveCell(const Widget& w) {
    wchar_t b[32]; swprintf_s(b, L"g:%d,%d", w.rc, w.row);
    shell::SetSetting((std::wstring(L"widget.") + w.id).c_str(), b);
}

void Position(Widget& wd, bool reset, bool animate = false) {
    Grid g = GridNow(wd.wnd);
    // Um widget largo ocupa duas colunas reais, incluindo o espaço extra de PassoX.
    // Assim suas bordas continuam alinhadas às de dois widgets pequenos na mesma grade.
    wd.w = Cols(wd) == 2 ? SMALL + PassoX(g) : SMALL;
    int rc = -1, row = -1, a, b;
    std::wstring saved = reset ? L"" : shell::Setting((std::wstring(L"widget.") + wd.id).c_str(), L"");
    wd.rc = -1;
    if (!saved.empty() && swscanf_s(saved.c_str(), L"g:%d,%d", &a, &b) == 2) { rc = a; row = b; }
    else if (!saved.empty() && swscanf_s(saved.c_str(), L"%d,%d", &a, &b) == 2) Nearest(g, wd, { a, b }, rc, row);  // posição antiga, em px
    else DefaultCell(wd, rc, row);
    rc = std::clamp(rc, 0, MaxRc(g, wd)); row = std::clamp(row, 0, MaxRow(g, wd));
    if (Overlaps(wd, rc, row)) Nearest(g, wd, CellPx(g, wd, rc, row), rc, row);
    wd.rc = rc; wd.row = row;
    POINT p = CellPx(g, wd, rc, row);
    int wpx = (int)std::lround(wd.w * g.sc), hpx = (int)std::lround(wd.h * g.sc);
    g_placing = true;
    UINT fl = SWP_NOZORDER | SWP_NOACTIVATE | (animate ? SWP_NOMOVE : 0);
    SetWindowPos(wd.back, nullptr, p.x, p.y, wpx, hpx, fl);
    SetWindowPos(wd.wnd, nullptr, p.x, p.y, wpx, hpx, fl);
    g_placing = false;
    if (animate) AnimateTo(wd, p);
}

void Show(Widget& wd, bool on) {
    wd.on = on;
    if (!on) wd.rc = -1;  // a casa fica livre
    if (on) {
        Position(wd, false);
        ShowWindow(wd.back, SW_SHOWNOACTIVATE);
        ShowWindow(wd.wnd, SW_SHOWNOACTIVATE);
        PlaceAtDesktop(wd);
        Paint(wd);
    } else {
        ShowWindow(wd.wnd, SW_HIDE);
        ShowWindow(wd.back, SW_HIDE);
    }
}

// Tamanho (issue #39): widget.<id>.tam = p, m ou g. O Nascer do Sol não tem o grande.
const float LARGE = MEDIUM;
bool TemTamanho(const Widget& wd, wchar_t t) { return !(wd.kind == K_SUN && t == L'g'); }
wchar_t TamanhoPadrao(const Widget& wd) { return wd.kind == K_WEATHER || wd.kind == K_WORLD || wd.kind >= K_MEDIA ? L'm' : L'p'; }
void AplicaTamanho(Widget& wd, wchar_t t) {
    if (!TemTamanho(wd, t)) t = TamanhoPadrao(wd);
    wd.w = t == L'p' ? SMALL : MEDIUM;
    wd.h = t == L'g' ? LARGE : SMALL;
}
wchar_t TamanhoDe(const Widget& wd) { return wd.h > SMALL + 1 ? L'g' : wd.w > SMALL + 1 ? L'm' : L'p'; }

Widget* Of(HWND h) { for (auto& w : g_w) if (w.wnd == h || w.back == h) return &w; return nullptr; }

void Click(Widget& wd, D2D1_POINT_2F p) {
    const wchar_t* target = nullptr;
    std::wstring url;
    switch (wd.kind) {
    case K_MEDIA:
        for (int i = 0; i < 3; i++) {
            auto& r = g_mediaBtn[i];
            if (r.right > r.left && p.x >= r.left - 4 && p.x < r.right + 4 && p.y >= r.top - 4 && p.y < r.bottom + 4) {
                ilhamidia::Control(i == 0 ? 3 : i == 1 ? 1 : 2);
                SetTimer(g_timer, 3, 350, nullptr);  // repaint once the app answered
                return;
            }
        }
        return;
    case K_POWER: {  // an outlet chip, or else the Power Hub app (its Start menu shortcut)
        if (PowerClick(p)) { Paint(wd); return; }
        PWSTR pp = nullptr;
        if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Programs, 0, nullptr, &pp))) {
            std::wstring lnk = std::wstring(pp) + L"\\Power Hub.lnk"; CoTaskMemFree(pp);
            if (GetFileAttributesW(lnk.c_str()) != INVALID_FILE_ATTRIBUTES) shell::Abrir(L"open", lnk.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        }
        return;
    }
    case K_GART: {  // the Гарт app (its Start menu shortcut)
        PWSTR pp = nullptr;
        if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Programs, 0, nullptr, &pp))) {
            std::wstring lnk = std::wstring(pp) + L"\\Гарт.lnk"; CoTaskMemFree(pp);
            if (GetFileAttributesW(lnk.c_str()) != INVALID_FILE_ATTRIBUTES) shell::Abrir(L"open", lnk.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        }
        return;
    }
    case K_DOWN: {  // the Downloads folder in the file manager (Arke)
        PWSTR pp = nullptr;
        if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Downloads, 0, nullptr, &pp))) { std::wstring d = pp; CoTaskMemFree(pp); shell::AbrirFinder(d); }
        return;
    }
    case K_WEATHER: case K_SUN: {
        std::wstring app = shell::dir + L"\\" EXE_WEATHER;  // como no Mac: o widget abre o app Tempo
        if (GetFileAttributesW(app.c_str()) != INVALID_FILE_ATTRIBUTES) { shell::Abrir(L"open", app.c_str(), nullptr, shell::dir.c_str(), SW_SHOWNORMAL); return; }
        url = L"https://www.google.com/search?q=tempo+" + City();
        for (auto& c : url) if (c == L' ') c = L'+';
        target = url.c_str(); break;
    }
    case K_CLOCK: case K_WORLD: target = L"ms-clock:"; break;
    case K_CALENDAR: {  // o app Calendário do WacOS (o "outlookcal:" dá erro sem o Outlook)
        std::wstring app = shell::dir + L"\\" EXE_CALENDAR;
        if (GetFileAttributesW(app.c_str()) != INVALID_FILE_ATTRIBUTES) { shell::Abrir(L"open", app.c_str(), nullptr, shell::dir.c_str(), SW_SHOWNORMAL); return; }
        target = L"outlookcal:"; break;
    }
    }
    if (target) shell::Abrir(L"open", target, nullptr, nullptr, SW_SHOWNORMAL);
}

void Menu(Widget* wd, POINT pt) {  // wd nulo: "Editar Widgets…" da mesa (só ligar/desligar e organizar)
    std::vector<ctxmenu::Item> items;
    for (size_t i = 0; i < g_w.size(); i++) {
        ctxmenu::Item it; it.label = Tr(g_w[i].name); it.id = 10 + (int)i; it.checked = g_w[i].on; items.push_back(it);
    }
    ctxmenu::Item sep; sep.separator = true; items.push_back(sep);
    // Tempo e Nascer do Sol: o local é o "Meu Local" do app Tempo; daqui abre o Tempo já na busca (Reddit, 21/11/2026:
    // "só dá para ver em Campinas")
    bool local = wd && (wd->kind == K_WEATHER || wd->kind == K_SUN);
    if (local) { ctxmenu::Item ed; ed.label = Tr(L"Editar Local…"); ed.id = 3; items.push_back(ed); }
    if (wd) {
        const wchar_t* nomes[] = { L"Pequeno", L"Médio", L"Grande" };
        const wchar_t tams[] = { L'p', L'm', L'g' };
        for (int i = 0; i < 3; i++) {
            if (!TemTamanho(*wd, tams[i])) continue;
            ctxmenu::Item t; t.label = Tr(nomes[i]); t.id = 20 + i; t.checked = TamanhoDe(*wd) == tams[i]; items.push_back(t);
        }
        ctxmenu::Item s2; s2.separator = true; items.push_back(s2);
        ctxmenu::Item rm; rm.label = Tr(L"Remover Widget"); rm.id = 1; items.push_back(rm);
    }
    ctxmenu::Item reset; reset.label = Tr(L"Organizar Widgets"); reset.id = 2; items.push_back(reset);
    HWND fg = GetForegroundWindow();
    DWORD ft = fg ? GetWindowThreadProcessId(fg, nullptr) : 0, me = GetCurrentThreadId();
    bool att = ft && ft != me && AttachThreadInput(me, ft, TRUE);
    // visível só enquanto o menu está aberto: sempre visível, o Windows passava o foco para ela ao minimizar
    // a janela da frente, e o teclado ia para uma janela invisível (#199)
    ShowWindow(g_menuOwner, SW_SHOWNA);
    SetForegroundWindow(g_menuOwner);
    if (att) AttachThreadInput(me, ft, FALSE);
    int id = ctxmenu::ShowItems(g_menuOwner, pt, items);
    ShowWindow(g_menuOwner, SW_HIDE);
    if (id == 3) {
        std::wstring exe = shell::dir + L"\\" EXE_WEATHER;
        shell::Abrir(L"open", exe.c_str(), L"--meu-local", shell::dir.c_str(), SW_SHOWNORMAL);
    } else if (id >= 20 && id <= 22 && wd) {  // outro tamanho: a mesma casa, ou a livre mais perto se não couber
        wchar_t t = L"pmg"[id - 20];
        if (t != TamanhoDe(*wd)) {
            AplicaTamanho(*wd, t);
            shell::SetSetting((std::wstring(L"widget.") + wd->id + L".tam").c_str(), std::wstring(1, t));
            Position(*wd, false);
            SaveCell(*wd);
            PlaceAtDesktop(*wd);
            Paint(*wd);
        }
    } else if (id == 1 && wd) { Show(*wd, false); shell::SetSetting((std::wstring(L"widget.") + wd->id + L".on").c_str(), L"0"); }
    else if (id == 2) {
        for (auto& w : g_w) w.rc = -1;
        for (auto& w : g_w) { shell::SetSetting((std::wstring(L"widget.") + w.id).c_str(), L""); if (w.on) Position(w, true, true); }
    } else if (id >= 10 && id < 10 + (int)g_w.size()) {
        Widget& t = g_w[id - 10];
        Show(t, !t.on);
        shell::SetSetting((std::wstring(L"widget.") + t.id + L".on").c_str(), t.on ? L"1" : L"0");
    }
}

// resizing by the bottom-left corner (the widgets hang from their right edge): 1 cell, 2 cells, 4 cells
bool AtGrip(const Widget& wd, POINT client) {
    float s = ui::Scale(wd.wnd), x = client.x / s, y = client.y / s;
    return x >= 0 && x < 22 && y > wd.h - 22 && y <= wd.h;
}
void ResizeTo(Widget& wd) {
    RECT r; GetWindowRect(wd.wnd, &r); POINT c; GetCursorPos(&c);
    float s = ui::Scale(wd.wnd), wantW = (r.right - c.x) / s, wantH = (c.y - r.top) / s;
    wchar_t t = wantH > (SMALL + LARGE) / 2 ? L'g' : wantW > (SMALL + MEDIUM) / 2 ? L'm' : L'p';
    if (!TemTamanho(wd, t)) t = L'm';
    if (t == TamanhoDe(wd)) return;
    AplicaTamanho(wd, t);
    shell::SetSetting((std::wstring(L"widget.") + wd.id + L".tam").c_str(), std::wstring(1, t));
    Position(wd, false);
    PlaceAtDesktop(wd);
    Paint(wd);
}

LRESULT CALLBACK Proc(HWND h, UINT m, WPARAM wp, LPARAM lp) {
    Widget* wd = Of(h);
    switch (m) {
    case WM_SETCURSOR:
        if (wd && LOWORD(lp) == HTCLIENT) {
            POINT c; GetCursorPos(&c); ScreenToClient(h, &c);
            if (g_resize || AtGrip(*wd, c)) { SetCursor(LoadCursorW(nullptr, IDC_SIZENESW)); return TRUE; }
        }
        break;
    case WM_MOUSELEAVE:
        if (g_gripHot && !g_resize) { Widget* o = g_gripHot; g_gripHot = nullptr; Paint(*o); }
        return 0;
    case WM_PAINT: { PAINTSTRUCT ps; BeginPaint(h, &ps); EndPaint(h, &ps); if (wd && wd->wnd == h) Paint(*wd); return 0; }
    case WM_MOUSEACTIVATE: return MA_NOACTIVATE;
    case WM_WINDOWPOSCHANGING: {  // só nós mexemos na ordem: ficam sempre logo acima da mesa
        auto* p = (WINDOWPOS*)lp;
        if (!g_placing) p->flags |= SWP_NOZORDER;
        break;
    }
    case WM_LBUTTONDOWN:
        if (wd && AtGrip(*wd, { (LONG)(short)LOWORD(lp), (LONG)(short)HIWORD(lp) })) { g_resize = wd; SetCapture(h); return 0; }
        if (wd) { g_drag = wd; GetCursorPos(&g_dragStart); RECT r; GetWindowRect(wd->wnd, &r); g_winStart = { r.left, r.top }; g_dragging = false; SetCapture(h); }
        return 0;
    case WM_MOUSEMOVE:
        if (g_resize && GetCapture() == h) { ResizeTo(*g_resize); return 0; }
        if (wd && !g_drag) {  // the resize corner shows on hover
            Widget* hot = AtGrip(*wd, { (LONG)(short)LOWORD(lp), (LONG)(short)HIWORD(lp) }) ? wd : nullptr;
            if (hot != g_gripHot) { Widget* o = g_gripHot; g_gripHot = hot; if (o) Paint(*o); if (hot) Paint(*hot); }
            TRACKMOUSEEVENT tme{ sizeof(tme), TME_LEAVE, h, 0 }; TrackMouseEvent(&tme);
        }
        if (g_drag && GetCapture() == h) {
            POINT c; GetCursorPos(&c);
            int dx = c.x - g_dragStart.x, dy = c.y - g_dragStart.y;
            // só vira arrastar depois de ~8 px: com 3 px um clique com a mão tremendo mudava o widget de casa
            // e gravava o lugar novo (os widgets "pulavam" para o meio da tela, 17/11/2026)
            int lim = std::max(8, GetSystemMetrics(SM_CXDRAG) * 2);
            if (!g_dragging && (abs(dx) > lim || abs(dy) > lim)) {  // começou a arrastar: por cima dos outros, sombra na casa atual
                g_dragging = true;
                g_moves.erase(std::remove_if(g_moves.begin(), g_moves.end(), [&](const Move& mv) { return mv.w == g_drag; }), g_moves.end());
                PlaceAtDesktop(*g_drag);
                Grid g = GridNow(g_drag->wnd);
                g_targetRc = g_drag->rc; g_targetRow = g_drag->row;
                g_drag->rc = -1;  // a casa dele fica livre enquanto arrasta
                if (g_targetRc < 0) Nearest(g, *g_drag, g_winStart, g_targetRc, g_targetRow);
                g_ghostTo = CellPx(g, *g_drag, g_targetRc, g_targetRow);
                g_gx = g_ghostTo.x; g_gy = g_ghostTo.y;
                PaintGhost(*g_drag);
                g_placing = true;
                SetWindowPos(g_ghost, g_drag->back, (int)g_gx, (int)g_gy, 0, 0, SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
                g_placing = false;
                Animate(true);
            }
            if (g_dragging) {
                POINT p{ g_winStart.x + dx, g_winStart.y + dy };
                MoveWin(*g_drag, p.x, p.y);
                Grid g = GridNow(g_drag->wnd);
                Nearest(g, *g_drag, p, g_targetRc, g_targetRow);
                g_ghostTo = CellPx(g, *g_drag, g_targetRc, g_targetRow);
            }
        }
        return 0;
    case WM_LBUTTONUP: case WM_CAPTURECHANGED:
        if (g_resize) {
            Widget* r = g_resize; g_resize = nullptr;
            if (m == WM_LBUTTONUP && GetCapture() == h) ReleaseCapture();
            SaveCell(*r); PlaceAtDesktop(*r); Paint(*r);
            return 0;
        }
        if (g_drag && (m == WM_CAPTURECHANGED || GetCapture() == h)) {
            Widget* d = g_drag; g_drag = nullptr;
            bool dragged = g_dragging; g_dragging = false;
            if (m == WM_LBUTTONUP) ReleaseCapture();
            if (dragged) {  // encaixa na casa com a mola
                d->rc = g_targetRc; d->row = g_targetRow;
                SaveCell(*d);
                AnimateTo(*d, CellPx(GridNow(d->wnd), *d, d->rc, d->row));
                Animate(true);
            } else if (m == WM_LBUTTONUP) {
                POINT c; GetCursorPos(&c); ScreenToClient(d->wnd, &c);
                float s = ui::Scale(d->wnd);
                Click(*d, D2D1::Point2F(c.x / s, c.y / s));
            }
        }
        return 0;
    case WM_RBUTTONUP:
        if (wd) { POINT c; GetCursorPos(&c); Menu(wd, c); }
        return 0;
    }
    return DefWindowProcW(h, m, wp, lp);
}

const UINT WM_WG_DESK = WM_APP + 62;
// a mesa veio para a frente (Win+D, "mostrar a área de trabalho", clique na mesa): os widgets sobem na hora
// (antes só na conferência de 3 s: no Win+D eles demoravam a aparecer)
void CALLBACK OnForeground(HWINEVENTHOOK, DWORD, HWND h, LONG obj, LONG, DWORD, DWORD) {
    if (obj != OBJID_WINDOW || !h) return;
    wchar_t c[32] = {}; GetClassNameW(h, c, 32);
    if (mesa::IsDeskClass(c)) PostMessageW(g_timer, WM_WG_DESK, 0, 0);
}

LRESULT CALLBACK TimerProc(HWND h, UINT m, WPARAM wp, LPARAM lp) {
    if (m == WM_WG_FRAME) { Frame(); return 0; }
    if (m == WM_WG_DESK) { if (!g_drag) for (auto& w : g_w) if (w.on && BelowDesktop(w)) { for (auto& x : g_w) if (x.on) PlaceAtDesktop(x); break; } return 0; }
    if (m == WM_WX_READY) { for (auto& w : g_w) if (w.kind == K_WEATHER || w.kind == K_SUN) Paint(w); return 0; }
    if (m == WM_DM_READY) { for (auto& w : g_w) if (w.kind == K_POWER || w.kind == K_DOWN || w.kind == K_GART) Paint(w); return 0; }
    if (m == WM_TIMER && wp == 3) { KillTimer(h, 3); for (auto& w : g_w) if (w.kind == K_MEDIA) Paint(w); return 0; }
    if (m == WM_TIMER && wp == 4) { KillTimer(h, 4); for (auto& w : g_w) if (w.kind == K_POWER) Paint(w); return 0; }  // the "turn off?" ask lapsed
    if (m == WM_TIMER && wp == 1) {
        SYSTEMTIME t; GetLocalTime(&t);
        SetTimer(h, 1, 1000 - t.wMilliseconds + 5, nullptr);  // na virada do segundo
        bool dark = ui::Dark();
        bool all = dark != g_dark || t.wMinute != g_lastMinute;
        g_dark = dark; g_lastMinute = t.wMinute;
        static int tick;
        bool checkZ = true;  // ordem das janelas: todo segundo, só pelo primeiro widget ligado (barato: para no primeiro achado)
        ++tick;
        {   // área de trabalho mudou (a barra de menus reservou a faixa de cima depois que os widgets nasceram, ou o
            // Dock mudou): reposiciona. O Shell muda a área sem avisar todo mundo, então o WM_SETTINGCHANGE não chegava
            // e os widgets ficavam por cima da barra de menus (17/11/2026)
            static RECT lastWork{};
            RECT work = shell::WorkAreaFor(MonitorFromPoint({ 0, 0 }, MONITOR_DEFAULTTOPRIMARY));  // a do Shell (issue #1)
            if (!EqualRect(&work, &lastWork) && !g_drag && g_moves.empty()) {
                bool first = lastWork.right == 0;
                lastWork = work;
                (void)first;  // também na primeira: os widgets podem ter nascido com a área antiga (sem a barra)
                for (auto& w : g_w) if (w.on) { Position(w, false); Paint(w); }
            }
        }
        bool below = false;
        if (checkZ) for (auto& w : g_w) if (w.on) { below = BelowDesktop(w); break; }
        for (auto& w : g_w) {
            if (!w.on) continue;
            if (below) PlaceAtDesktop(w);
            bool media = false;
            if (w.kind == K_MEDIA) {  // playing: the time moves every second; otherwise only when the track/state changed
                ilhamidia::Now mn = ilhamidia::Get(g_artGen);
                std::wstring key = mn.has ? mn.title + L"\x1f" + mn.artist + (mn.playing ? L"\x1fp" : L"") : L"";
                media = mn.playing || key != g_mediaKey || mn.artGen != g_artGen;
            }
            if (all || media || w.kind == K_CLOCK || w.kind == K_WORLD) Paint(w);
        }
        return 0;
    }
    if (m == WM_TIMER && wp == 2) { Fetch(); return 0; }
    if (m == WM_DISPLAYCHANGE || (m == WM_SETTINGCHANGE && wp == SPI_SETWORKAREA)) {
        for (auto& w : g_w) if (w.on) { Position(w, false); Paint(w); }
        return 0;
    }
    return DefWindowProcW(h, m, wp, lp);
}

LRESULT CALLBACK BackProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_MOUSEACTIVATE) return MA_NOACTIVATE;
    if (m == WM_WINDOWPOSCHANGING && !g_placing) ((WINDOWPOS*)l)->flags |= SWP_NOZORDER;
    return DefWindowProcW(h, m, w, l);
}

}  // namespace

// "Editar Widgets…" (menu da mesa e da Central): a lista dos widgets para ligar ou desligar, mesmo sem nenhum na
// tela (antes só dava pelo menu de um widget: removidos todos, não havia como trazer de volta)
void widgets::EditMenu(POINT pt) { if (!g_w.empty()) Menu(nullptr, pt); }

// Ajustes > Mesa e Dock > Personalizar a Mesa liga/desliga cada widget (widget.<id>.on): segue o arquivo
void widgets::SettingsChanged() {
    // a cidade do tempo mudou (Tempo > Usar como Meu Local, ou "Editar Local…" do widget): busca já, sem esperar 15 min
    static cidade::Padrao def;
    static std::wstring lastPlace = shell::Setting(L"tempoLat", def.lat.c_str()) + L"," + shell::Setting(L"tempoLon", def.lon.c_str());
    std::wstring place = shell::Setting(L"tempoLat", def.lat.c_str()) + L"," + shell::Setting(L"tempoLon", def.lon.c_str());
    if (place != lastPlace) { lastPlace = place; Fetch(); }
    for (auto& wd : g_w) {
        if (!wd.wnd) continue;
        bool want = shell::Setting((std::wstring(L"widget.") + wd.id + L".on").c_str(), L"1") != L"0";
        if (want != wd.on) Show(wd, want);
    }
}

void widgets::Create(HINSTANCE hi) {
    WNDCLASSW bc{}; bc.lpfnWndProc = BackProc; bc.hInstance = hi; bc.lpszClassName = L"ShellWidgetFundo";
    RegisterClassW(&bc);
    WNDCLASSW wc{}; wc.lpfnWndProc = Proc; wc.hInstance = hi; wc.lpszClassName = L"ShellWidget"; wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    RegisterClassW(&wc);
    WNDCLASSW tc{}; tc.lpfnWndProc = TimerProc; tc.hInstance = hi; tc.lpszClassName = L"ShellWidgetsRelogio";
    RegisterClassW(&tc);
    g_timer = CreateWindowExW(WS_EX_TOOLWINDOW, tc.lpszClassName, L"", WS_POPUP, 0, 0, 0, 0, nullptr, nullptr, hi, nullptr);  // recebe WM_DISPLAYCHANGE
    WNDCLASSW gc{}; gc.lpfnWndProc = BackProc; gc.hInstance = hi; gc.lpszClassName = L"ShellWidgetSombra";
    RegisterClassW(&gc);
    g_ghost = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_LAYERED | WS_EX_TRANSPARENT, gc.lpszClassName, L"", WS_POPUP, 0, 0, 10, 10, nullptr, nullptr, hi, nullptr);
    g_ghostS.hwnd = g_ghost;
    g_menuOwner = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_LAYERED, tc.lpszClassName, L"", WS_POPUP, -32000, -32000, 1, 1, nullptr, nullptr, hi, nullptr);
    SetLayeredWindowAttributes(g_menuOwner, 0, 0, LWA_ALPHA);
    apps::ours.push_back(g_menuOwner);
    apps::ours.push_back(g_ghost);

    g_w = { { K_WEATHER, L"tempo", L"Tempo", MEDIUM, SMALL },
            { K_CLOCK, L"relogio", L"Relógio", SMALL, SMALL },
            { K_CALENDAR, L"calendario", L"Calendário", SMALL, SMALL },
            { K_WORLD, L"mundial", L"Relógio Mundial", MEDIUM, SMALL },
            { K_SUN, L"sol", L"Nascer do Sol", SMALL, SMALL },
            { K_MEDIA, L"musica", L"Música", MEDIUM, SMALL },
            { K_DOWN, L"downloads", L"Downloads", MEDIUM, SMALL },
            { K_POWER, L"energia", L"Energia", MEDIUM, SMALL },
            { K_GART, L"gart", L"Гарт", MEDIUM, SMALL } };
    g_w.reserve(g_w.size());
    g_dark = ui::Dark();
    LoadCache();
    for (auto& wd : g_w) {
        wd.back = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_NOREDIRECTIONBITMAP, bc.lpszClassName, L"", WS_POPUP, 0, 0, 10, 10, nullptr, nullptr, hi, nullptr);
        if (!wd.back) continue;
        wd.glass = backdrop::Attach(wd.back);
        if (!wd.glass) {
            DestroyWindow(wd.back);
            wd.back = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, bc.lpszClassName, L"", WS_POPUP, 0, 0, 10, 10, nullptr, nullptr, hi, nullptr);
            DWORD corner = 2; DwmSetWindowAttribute(wd.back, 33, &corner, sizeof(corner));
            ui::Acrylic(wd.back, g_dark ? 0x60201E1Eu : 0x30F6F6F6u);
        } else { DWORD corner = 1; DwmSetWindowAttribute(wd.back, 33, &corner, sizeof(corner)); }
        COLORREF none = 0xFFFFFFFE;
        DwmSetWindowAttribute(wd.back, 34, &none, sizeof(none));
        BOOL off = TRUE; DwmSetWindowAttribute(wd.back, DWMWA_TRANSITIONS_FORCEDISABLED, &off, sizeof(off));
        wd.wnd = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_NOREDIRECTIONBITMAP, wc.lpszClassName, wd.name, WS_POPUP, 0, 0, 10, 10, wd.back, nullptr, hi, nullptr);
        if (!wd.wnd) continue;
        DwmSetWindowAttribute(wd.wnd, DWMWA_TRANSITIONS_FORCEDISABLED, &off, sizeof(off));
        apps::ours.push_back(wd.wnd);
        apps::ours.push_back(wd.back);
        wd.s.hwnd = wd.wnd;
        {
            std::wstring t = shell::Setting((std::wstring(L"widget.") + wd.id + L".tam").c_str(), L"");
            if (!t.empty()) AplicaTamanho(wd, t[0]);
        }
        Show(wd, shell::Setting((std::wstring(L"widget.") + wd.id + L".on").c_str(), L"1") != L"0");
    }
    SetTimer(g_timer, 1, 1000, nullptr);
    SetTimer(g_timer, 2, 15 * 60 * 1000, nullptr);
    SetWinEventHook(EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND, nullptr, OnForeground, 0, 0, WINEVENT_OUTOFCONTEXT);
    Fetch();
    dadosmesa::Start(g_timer, WM_DM_READY);
    Log(L"widgets: %zu na mesa (tempo de %ls)", g_w.size(), City().c_str());
}

std::vector<RECT> widgets::Areas() {
    std::vector<RECT> r;
    for (auto& w : g_w) if (w.on && w.wnd && IsWindowVisible(w.wnd)) { RECT x; GetWindowRect(w.wnd, &x); r.push_back(x); }
    return r;
}
