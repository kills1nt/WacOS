// Data for the desktop widgets that do not come from the shell itself (widgets.cpp paints them):
//  - Power Hub: the owner's charging stations, from his power-hub server (GET /v1/snapshot). The address, the token
//    and the server certificate's SHA-256 live in %APPDATA%\Shell\powerhub.txt (url=, token=, cert_sha256=), never in
//    the repo. The server uses its own CA, so the certificate is pinned: /health first without the token, the pin is
//    checked, then the snapshot on the same session.
//  - Downloads: Steam (appmanifest_*.acf of every library: BytesDownloaded / BytesToDownload while an update runs),
//    qBittorrent (its Web UI API on localhost when enabled with "bypass authentication for localhost"; otherwise
//    widgets.cpp shows the speed from its tray tooltip) and the browsers (*.crdownload / *.part growing in Downloads).
// One worker thread; the UI thread reads copies under a mutex and gets a message when something changed.
#include "shell.h"
#include <winhttp.h>
#include <wincrypt.h>
#include <shlobj.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#pragma comment(lib, "winhttp.lib")
#pragma comment(lib, "crypt32.lib")
#include <winsqlite/winsqlite3.h>  // the system's SQLite (Windows 10+): reads Гарт's database
#pragma comment(lib, "winsqlite3.lib")
#include <climits>
#ifndef WINHTTP_OPTION_DECOMPRESSION
#define WINHTTP_OPTION_DECOMPRESSION 118
#define WINHTTP_DECOMPRESSION_FLAG_ALL 3
#endif

namespace {

// ---------------------------------------------------------------- a small JSON reader (objects, arrays, scalars)
struct J {
    enum T { NUL, BOOL, NUM, STR, ARR, OBJ } t = NUL;
    bool b = false; double n = 0; std::string s;
    std::vector<J> a; std::vector<std::pair<std::string, J>> o;
    const J* get(const char* k) const { if (t == OBJ) for (auto& p : o) if (p.first == k) return &p.second; return nullptr; }
    double num(const char* k, double def = 0) const { auto* v = get(k); return v && v->t == NUM ? v->n : def; }
    bool flag(const char* k) const { auto* v = get(k); return v && v->t == BOOL && v->b; }
    std::string str(const char* k) const { auto* v = get(k); return v && v->t == STR ? v->s : std::string(); }
};
struct Parser {
    const char* p; const char* e; int depth = 0;
    void ws() { while (p < e && (*p == ' ' || *p == '\n' || *p == '\r' || *p == '\t')) p++; }
    bool lit(const char* w) { size_t n = strlen(w); if ((size_t)(e - p) >= n && !memcmp(p, w, n)) { p += n; return true; } return false; }
    bool str(std::string& out) {
        if (p >= e || *p != '"') return false;
        p++;
        while (p < e && *p != '"') {
            if (*p == '\\' && p + 1 < e) {
                p++;
                switch (*p) {
                case 'n': out += '\n'; break; case 't': out += '\t'; break; case 'r': break; case 'b': case 'f': break;
                case 'u': {
                    if (e - p < 5) return false;
                    unsigned cp = strtoul(std::string(p + 1, p + 5).c_str(), nullptr, 16); p += 4;
                    if (cp >= 0xD800 && cp < 0xDC00 && e - p >= 7 && p[1] == '\\' && p[2] == 'u') {
                        unsigned lo = strtoul(std::string(p + 3, p + 7).c_str(), nullptr, 16);
                        if (lo >= 0xDC00 && lo < 0xE000) { cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00); p += 6; }
                    }
                    if (cp < 0x80) out += (char)cp;
                    else if (cp < 0x800) { out += (char)(0xC0 | (cp >> 6)); out += (char)(0x80 | (cp & 63)); }
                    else if (cp < 0x10000) { out += (char)(0xE0 | (cp >> 12)); out += (char)(0x80 | ((cp >> 6) & 63)); out += (char)(0x80 | (cp & 63)); }
                    else { out += (char)(0xF0 | (cp >> 18)); out += (char)(0x80 | ((cp >> 12) & 63)); out += (char)(0x80 | ((cp >> 6) & 63)); out += (char)(0x80 | (cp & 63)); }
                    break;
                }
                default: out += *p;
                }
                p++;
            } else out += *p++;
        }
        if (p >= e) return false;
        p++;
        return true;
    }
    bool val(J& v) {
        if (++depth > 64) return false;
        ws();
        bool ok = true;
        if (p >= e) ok = false;
        else if (*p == '{') {
            v.t = J::OBJ; p++; ws();
            if (p < e && *p == '}') p++;
            else for (;;) {
                ws(); std::string k;
                if (!str(k)) { ok = false; break; }
                ws(); if (p >= e || *p != ':') { ok = false; break; } p++;
                J c; if (!val(c)) { ok = false; break; }
                v.o.emplace_back(std::move(k), std::move(c));
                ws(); if (p < e && *p == ',') { p++; continue; }
                if (p < e && *p == '}') { p++; break; }
                ok = false; break;
            }
        } else if (*p == '[') {
            v.t = J::ARR; p++; ws();
            if (p < e && *p == ']') p++;
            else for (;;) {
                J c; if (!val(c)) { ok = false; break; }
                v.a.push_back(std::move(c));
                ws(); if (p < e && *p == ',') { p++; continue; }
                if (p < e && *p == ']') { p++; break; }
                ok = false; break;
            }
        } else if (*p == '"') { v.t = J::STR; ok = str(v.s); }
        else if (lit("true")) { v.t = J::BOOL; v.b = true; }
        else if (lit("false")) { v.t = J::BOOL; v.b = false; }
        else if (lit("null")) v.t = J::NUL;
        else { char* end = nullptr; v.n = strtod(p, &end); if (end == p) ok = false; else { v.t = J::NUM; p = end; } }
        depth--;
        return ok;
    }
};
bool ParseJson(const std::string& s, J& out) { Parser ps{ s.data(), s.data() + s.size() }; return ps.val(out); }

std::wstring W(const std::string& s) {
    if (s.empty()) return L"";
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring w(n, L'\0'); MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), n);
    return w;
}

std::wstring AppData() {
    PWSTR p = nullptr; std::wstring d;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_RoamingAppData, 0, nullptr, &p))) { d = p; CoTaskMemFree(p); }
    return d;
}

std::map<std::wstring, std::wstring> ReadKv(const std::wstring& file) {
    std::map<std::wstring, std::wstring> kv;
    FILE* f = nullptr;
    if (_wfopen_s(&f, file.c_str(), L"r, ccs=UTF-8") || !f) return kv;
    wchar_t line[2048];
    while (fgetws(line, 2048, f)) {
        std::wstring s = line;
        while (!s.empty() && (s.back() == L'\n' || s.back() == L'\r' || s.back() == L' ')) s.pop_back();
        if (!s.empty() && s[0] == 0xFEFF) s.erase(0, 1);
        size_t eq = s.find(L'=');
        if (eq == std::wstring::npos || s[0] == L'#' || s[0] == L';' || s[0] == L'[') continue;
        kv[s.substr(0, eq)] = s.substr(eq + 1);
    }
    fclose(f);
    return kv;
}

std::mutex g_mx;
dadosmesa::Power g_power;
std::vector<dadosmesa::Down> g_downs;
HWND g_notify; UINT g_msg;
std::atomic<bool> g_started{ false };

void Changed() { if (g_notify) PostMessageW(g_notify, g_msg, 0, 0); }

// ---------------------------------------------------------------- HTTP
struct Http {
    HINTERNET ses = nullptr, con = nullptr;
    ~Http() { if (con) WinHttpCloseHandle(con); if (ses) WinHttpCloseHandle(ses); }
};
// one GET; status and body out. secure: https with the unknown CA allowed (the pin is checked by the caller)
bool Get(Http& h, const std::wstring& path, bool secure, const std::wstring& headers, DWORD& status, std::string& body,
         std::string* certSha = nullptr, size_t limit = 8 << 20) {
    status = 0; body.clear();
    HINTERNET req = WinHttpOpenRequest(h.con, L"GET", path.c_str(), nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                       secure ? WINHTTP_FLAG_SECURE : 0);
    if (!req) return false;
    if (secure) {
        DWORD f = SECURITY_FLAG_IGNORE_UNKNOWN_CA | SECURITY_FLAG_IGNORE_CERT_CN_INVALID;
        WinHttpSetOption(req, WINHTTP_OPTION_SECURITY_FLAGS, &f, sizeof(f));
    }
    bool ok = WinHttpSendRequest(req, headers.empty() ? WINHTTP_NO_ADDITIONAL_HEADERS : headers.c_str(), (DWORD)-1L,
                                 WINHTTP_NO_REQUEST_DATA, 0, 0, 0) && WinHttpReceiveResponse(req, nullptr);
    if (ok) {
        DWORD sz = sizeof(status);
        WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, nullptr, &status, &sz, nullptr);
        if (certSha) {
            PCCERT_CONTEXT ctx = nullptr; DWORD cs = sizeof(ctx);
            certSha->clear();
            if (WinHttpQueryOption(req, WINHTTP_OPTION_SERVER_CERT_CONTEXT, &ctx, &cs) && ctx) {
                BYTE hash[32]; DWORD hl = sizeof(hash);
                if (CryptHashCertificate2(L"SHA256", 0, nullptr, ctx->pbCertEncoded, ctx->cbCertEncoded, hash, &hl)) {
                    char hx[3];
                    for (DWORD i = 0; i < hl; i++) { sprintf_s(hx, "%02x", hash[i]); *certSha += hx; }
                }
                CertFreeCertificateContext(ctx);
            }
        }
        DWORD avail = 0;
        while (WinHttpQueryDataAvailable(req, &avail) && avail && body.size() < limit) {
            std::string chunk(avail, '\0'); DWORD got = 0;
            if (!WinHttpReadData(req, chunk.data(), avail, &got) || !got) break;
            body.append(chunk.data(), got);
        }
    }
    WinHttpCloseHandle(req);
    return ok;
}
// one POST with a JSON body (the certificate pin was checked by a GET on the same session just before)
bool PostJson(Http& h, const std::wstring& path, bool secure, const std::wstring& headers, const std::string& data, DWORD& status, std::string& body) {
    status = 0; body.clear();
    HINTERNET req = WinHttpOpenRequest(h.con, L"POST", path.c_str(), nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                       secure ? WINHTTP_FLAG_SECURE : 0);
    if (!req) return false;
    if (secure) {
        DWORD f = SECURITY_FLAG_IGNORE_UNKNOWN_CA | SECURITY_FLAG_IGNORE_CERT_CN_INVALID;
        WinHttpSetOption(req, WINHTTP_OPTION_SECURITY_FLAGS, &f, sizeof(f));
    }
    std::wstring hd = headers + L"\r\nContent-Type: application/json";
    bool ok = WinHttpSendRequest(req, hd.c_str(), (DWORD)-1L, (LPVOID)data.data(), (DWORD)data.size(), (DWORD)data.size(), 0) &&
              WinHttpReceiveResponse(req, nullptr);
    if (ok) {
        DWORD sz = sizeof(status);
        WinHttpQueryHeaders(req, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, nullptr, &status, &sz, nullptr);
        DWORD avail = 0;
        while (WinHttpQueryDataAvailable(req, &avail) && avail && body.size() < 65536) {
            std::string chunk(avail, '\0'); DWORD got = 0;
            if (!WinHttpReadData(req, chunk.data(), avail, &got) || !got) break;
            body.append(chunk.data(), got);
        }
    }
    WinHttpCloseHandle(req);
    return ok;
}

// ---------------------------------------------------------------- Power Hub
// The owner's cascade (power-hub src/lib/derive.ts chain()): wall -> DELTA Lite (STREAM) -> DELTA 2 -> PC, the AC50P
// feeding the DELTA 2 over XT60 (12 V). In an outage the DELTA Lite drains first (the DELTA 2 passes its power through),
// then the DELTA 2, topped up by the AC50P when its DC output is on. Minutes at the current house load.
void Chain(dadosmesa::Power& r, const std::vector<const J*>& raws) {
    const double EFF_INV = 0.9, EFF_DC = 0.85;
    int lite = -1, d2 = -1, bt = -1;
    for (int i = 0; i < (int)r.st.size(); i++) {
        auto& s = r.st[i];
        if (!s.online) continue;
        if (s.kind == L"stream" && lite < 0) lite = i;
        else if (s.kind == L"delta2" && d2 < 0) d2 = i;
        else if (s.kind == L"bluetti" && bt < 0) bt = i;
    }
    auto raw = [&](int i) -> const J* { return i >= 0 ? raws[i]->get("raw") : nullptr; };
    auto rawNum = [&](int i, const char* k, double def) { const J* rj = raw(i); auto* v = rj ? rj->get(k) : nullptr; return v && v->t == J::NUM ? v->n : def; };
    auto usable = [&](int i) { const J& s = *raws[i]; return std::max(0.0, s.num("soc") - s.num("min_soc")) / 100.0 * s.num("cap_wh"); };
    if (d2 < 0) {  // no DELTA 2 online: each station on its own at its own load
        for (int i = 0; i < (int)r.st.size(); i++) if (r.st[i].online && r.st[i].outW >= 5) r.st[i].minutes = usable(i) * EFF_INV / r.st[i].outW * 60;
        return;
    }
    double load = rawNum(d2, "pd.wattsOutSum", r.st[d2].outW), d2AcIn = rawNum(d2, "inv.inputWatts", 0);
    double liteOther = lite >= 0 ? std::max(0.0, r.st[lite].outW - d2AcIn) : 0;
    const J* btRaw = raw(bt);
    const J* dc = btRaw ? btRaw->get("dc_on") : nullptr;
    bool btFeeds = dc && ((dc->t == J::BOOL && dc->b) || (dc->t == J::NUM && dc->n != 0));
    double liteWh = lite >= 0 ? usable(lite) * EFF_INV : 0, d2Wh = usable(d2) * EFF_INV, btWh = bt >= 0 ? usable(bt) * EFF_DC * EFF_INV : 0;
    r.loadW = load;
    if (load < 5) return;
    double liteMin = lite >= 0 && liteWh > 1 ? liteWh / (load + liteOther) * 60 : 0;
    double d2Min = (d2Wh + (btFeeds ? btWh : 0)) / load * 60;
    if (lite >= 0) r.st[lite].minutes = liteWh / (load + liteOther) * 60;
    r.st[d2].minutes = d2Wh / load * 60;
    if (bt >= 0) r.st[bt].minutes = btWh / load * 60;
    r.minutes = liteMin + d2Min;
}

// The power-hub server, opened and checked: /health first without the token, the certificate pinned, only then the
// token goes out (FetchPower and SetOutlet). error: "" ok, "url", "offline", "cert".
struct Hub { Http h; std::wstring base, auth; bool secure = false, configured = false; std::wstring error; };
void OpenHub(Hub& c) {
    auto kv = ReadKv(AppData() + L"\\Shell\\powerhub.txt");
    std::wstring url = kv[L"url"], token = kv[L"token"], pin = kv[L"cert_sha256"];
    c.configured = !url.empty() && !token.empty();
    if (!c.configured) return;
    URL_COMPONENTS uc{ sizeof(uc) };
    wchar_t host[256] = {}, path[1024] = {};
    uc.lpszHostName = host; uc.dwHostNameLength = 256; uc.lpszUrlPath = path; uc.dwUrlPathLength = 1024;
    if (!WinHttpCrackUrl(url.c_str(), 0, 0, &uc)) { c.error = L"url"; return; }
    c.base = path; while (!c.base.empty() && c.base.back() == L'/') c.base.pop_back();
    c.secure = uc.nScheme == INTERNET_SCHEME_HTTPS;
    c.auth = L"Authorization: Bearer " + token;
    c.h.ses = WinHttpOpen(L"WacOS-Widgets/1.0", WINHTTP_ACCESS_TYPE_NO_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (c.h.ses) {
        WinHttpSetTimeouts(c.h.ses, 5000, 5000, 8000, 15000);
        DWORD dec = WINHTTP_DECOMPRESSION_FLAG_ALL; WinHttpSetOption(c.h.ses, WINHTTP_OPTION_DECOMPRESSION, &dec, sizeof(dec));
        c.h.con = WinHttpConnect(c.h.ses, host, uc.nPort, 0);
    }
    DWORD st = 0; std::string body, sha;
    if (!c.h.con || !Get(c.h, c.base + L"/health", c.secure, L"", st, body, c.secure ? &sha : nullptr) || st != 200) c.error = L"offline";
    else if (c.secure && (pin.empty() || _wcsicmp(W(sha).c_str(), pin.c_str()) != 0)) {
        c.error = L"cert";
        Log(L"widgets: Power Hub: o certificado do servidor não confere com cert_sha256 (%hs)", sha.c_str());
    }
}

// Outlet commands in flight ("sn|key" -> the state asked for). PowerNow shows the wanted state until the snapshot
// agrees or 25 s pass; a failed one shows "failed" for 6 s.
struct Want { int on = 0; ULONGLONG until = 0, failUntil = 0; };
std::map<std::wstring, Want> g_want;
std::atomic<ULONGLONG> g_powerAt{ 0 };  // next snapshot fetch (0 = now)
HANDLE g_wake;

void FetchPower() {
    dadosmesa::Power r;
    Hub c; OpenHub(c);
    r.configured = c.configured;
    if (!c.configured || !c.error.empty()) { r.error = c.error; std::lock_guard<std::mutex> l(g_mx); g_power = r; return; }
    Http& h = c.h; std::wstring base = c.base; bool secure = c.secure;
    DWORD st = 0; std::string body;
    if (!Get(h, base + L"/v1/snapshot", secure, c.auth, st, body) || st != 200) {
        r.error = st == 401 ? L"token" : L"offline";
    } else {
        J j;
        if (!ParseJson(body, j)) r.error = L"json";
        else if (const J* snap = j.get("snap")) {
            r.ok = true;
            r.grid = snap->flag("grid");
            std::vector<const J*> raws;
            if (const J* sts = snap->get("stations"); sts && sts->t == J::ARR)
                for (auto& s : sts->a) {
                    dadosmesa::Station x;
                    x.name = W(s.str("name")); x.kind = W(s.str("kind"));
                    x.soc = (float)s.num("soc"); x.inW = (float)s.num("in_w"); x.outW = (float)s.num("out_w");
                    x.online = s.flag("online") && !(s.get("error") && s.get("error")->t == J::STR);
                    if (auto* m = s.get("minutes_left"); m && m->t == J::NUM) x.minLeft = (int)m->n;
                    if (auto* m = s.get("minutes_to_full"); m && m->t == J::NUM) x.minFull = (int)m->n;
                    {   // the AC outlets the widget switches (power-hub model.rs WATCH: DELTA 2 "ac", STREAM "relay2/3")
                        const J* raw = s.get("raw");
                        auto rawOn = [&](const char* k) -> int {
                            const J* v = raw ? raw->get(k) : nullptr;
                            if (!v) return -1;
                            if (v->t == J::BOOL) return v->b ? 1 : 0;
                            if (v->t == J::NUM) return v->n != 0 ? 1 : 0;
                            return -1;
                        };
                        auto rawW = [&](const char* k) { const J* v = raw ? raw->get(k) : nullptr; return v && v->t == J::NUM ? (float)v->n : -1.f; };
                        std::wstring sn = W(s.str("sn"));
                        if (!sn.empty() && x.kind == L"delta2") {
                            int on = rawOn("mppt.cfgAcEnabled"); if (on < 0) on = rawOn("inv.cfgAcEnabled");
                            dadosmesa::Outlet o; o.sn = sn; o.key = L"ac"; o.label = L"DELTA 2"; o.kind = x.kind; o.on = x.online ? on : -1; o.watts = rawW("inv.outputWatts");
                            r.outlets.push_back(o);
                        } else if (!sn.empty() && x.kind == L"stream") {
                            const char* f[2] = { "relay2Onoff", "relay3Onoff" };
                            for (int i = 0; i < 2; i++) {
                                dadosmesa::Outlet o; o.sn = sn; o.key = i ? L"relay3" : L"relay2"; o.label = i ? L"Lite 2" : L"Lite 1"; o.kind = x.kind;
                                o.on = x.online ? rawOn(f[i]) : -1;
                                r.outlets.push_back(o);
                            }
                        }
                    }
                    r.st.push_back(std::move(x));
                    raws.push_back(&s);
                }
            Chain(r, raws);
            if (const J* sc = snap->get("schedule"); sc && sc->t == J::OBJ) {
                r.group = W(sc->str("group"));
                if (const J* days = sc->get("days"); days && days->t == J::ARR)
                    for (auto& d : days->a) {
                        dadosmesa::Day day; day.startMs = (long long)d.num("start_ms");
                        if (const J* sl = d.get("slots"); sl && sl->t == J::ARR)
                            for (auto& x : sl->a) day.slots.push_back({ (int)x.num("start"), (int)x.num("end"), x.str("kind") != "off" });
                        r.days.push_back(std::move(day));
                    }
            }
        }
    }
    std::lock_guard<std::mutex> l(g_mx);
    g_power = r;
}

// ---------------------------------------------------------------- Гарт
// The training app keeps everything in one SQLite file (table doc: kind, id, day, data JSON, deleted). It is opened
// read-only through the system's winsqlite3 (WAL: Гарт may write at the same time). Re-read when the file changes.
long long DayNum(int y, int m, int d) {  // days since 1970-01-01 (civil calendar), like gart date::parse
    y -= m <= 2; long long era = (y >= 0 ? y : y - 399) / 400; unsigned yoe = (unsigned)(y - era * 400);
    unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1; unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + (long long)doe - 719468;
}
long long ParseDay(const std::string& s) {
    int y = 0, m = 0, d = 0;
    if (s.size() < 10 || sscanf_s(s.c_str(), "%d-%d-%d", &y, &m, &d) != 3) return LLONG_MIN;
    return DayNum(y, m, d);
}
std::string FmtDay(long long n) {
    n += 719468; long long era = (n >= 0 ? n : n - 146096) / 146097; unsigned doe = (unsigned)(n - era * 146097);
    unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365; long long y = (long long)yoe + era * 400;
    unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100); unsigned mp = (5 * doy + 2) / 153;
    unsigned d = doy - (153 * mp + 2) / 5 + 1, m = mp < 10 ? mp + 3 : mp - 9; y += m <= 2;
    char b[16]; sprintf_s(b, "%04lld-%02u-%02u", y, m, d); return b;
}
int Weekday(long long n) { return (int)(((n + 3) % 7 + 7) % 7); }  // 0 = Monday

struct Doc { std::string kind, id, day; J data; };
std::wstring GartDb() { return AppData() + L"\\ua.kills1nt.gart\\gart.sqlite3"; }
ULONGLONG GartStamp() {  // the newest write time of the database and its WAL
    ULONGLONG t = 0;
    for (const wchar_t* s : { L"", L"-wal" }) {
        WIN32_FILE_ATTRIBUTE_DATA fa{};
        if (GetFileAttributesExW((GartDb() + s).c_str(), GetFileExInfoStandard, &fa))
            t = std::max(t, ((ULONGLONG)fa.ftLastWriteTime.dwHighDateTime << 32) | fa.ftLastWriteTime.dwLowDateTime);
    }
    return t;
}
dadosmesa::Gart g_gart;
ULONGLONG g_gartStamp = 0, g_gartAt = 0;

void FetchGart() {
    dadosmesa::Gart r;
    std::wstring file = GartDb();
    if (GetFileAttributesW(file.c_str()) == INVALID_FILE_ATTRIBUTES) { r.error = L"none"; std::lock_guard<std::mutex> l(g_mx); g_gart = r; return; }
    sqlite3* db = nullptr;
    std::string uri;  // sqlite3_open_v2 takes a UTF-8 path
    {
        int n = WideCharToMultiByte(CP_UTF8, 0, file.c_str(), -1, nullptr, 0, nullptr, nullptr);
        if (n > 1) { uri.resize(n - 1); WideCharToMultiByte(CP_UTF8, 0, file.c_str(), -1, uri.data(), n, nullptr, nullptr); }
    }
    std::vector<Doc> docs;
    if (sqlite3_open_v2(uri.c_str(), &db, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK) {
        sqlite3_busy_timeout(db, 1500);
        sqlite3_stmt* st = nullptr;
        if (sqlite3_prepare_v2(db, "SELECT kind, id, day, data FROM doc WHERE deleted = 0 AND kind IN ('profile','meta','program','session','weight','eat') ORDER BY kind, day, updated", -1, &st, nullptr) == SQLITE_OK) {
            while (sqlite3_step(st) == SQLITE_ROW) {
                Doc d;
                auto col = [&](int i) { const unsigned char* t = sqlite3_column_text(st, i); return t ? std::string((const char*)t) : std::string(); };
                d.kind = col(0); d.id = col(1); d.day = col(2);
                if (ParseJson(col(3), d.data)) docs.push_back(std::move(d));
            }
            sqlite3_finalize(st);
        } else r.error = L"db";
    } else r.error = L"db";
    if (db) sqlite3_close(db);
    if (!r.error.empty()) { std::lock_guard<std::mutex> l(g_mx); g_gart = r; return; }

    const J* prof = nullptr; const J* meta = nullptr;
    for (auto& d : docs) { if (d.kind == "profile" && d.id == "me") prof = &d.data; if (d.kind == "meta" && d.id == "state") meta = &d.data; }
    if (!prof) { r.error = L"profile"; std::lock_guard<std::mutex> l(g_mx); g_gart = r; return; }
    SYSTEMTIME now; GetLocalTime(&now);
    long long t = DayNum(now.wYear, now.wMonth, now.wDay);
    std::string today = FmtDay(t);
    r.todayWd = Weekday(t);
    r.time = W(prof->str("time"));
    if (const J* ds = prof->get("days"); ds && ds->t == J::ARR) for (auto& x : ds->a) if (x.t == J::NUM && x.n >= 0 && x.n < 7) r.planned[(int)x.n] = true;
    int nDays = 0; for (bool b : r.planned) nDays += b;

    // the program: the one meta points to, else the newest
    std::string progId = meta ? meta->str("program") : std::string();
    const J* prog = nullptr;
    for (auto& d : docs) if (d.kind == "program" && (progId.empty() || d.id == progId)) prog = &d.data;
    // workouts: one in progress today wins over the pointer (api.rs state())
    const J* open = nullptr;
    for (auto& d : docs) if (d.kind == "session") {
        const J* f = d.data.get("finished");
        bool finished = f && f->t == J::NUM;
        if (finished) r.total++;
        if (!finished && d.data.str("day") == today) open = &d.data;
        long long dn = ParseDay(d.data.str("day"));
        if (finished && dn != LLONG_MIN) {
            long long monday = t - r.todayWd;
            if (dn >= monday && dn < monday + 7) r.done[dn - monday] = true;
            if (dn == t) r.doneToday = true;
        }
    }
    r.open = open != nullptr;
    if (prog) {
        r.split = W(prog->str("split"));
        int weeks = (int)prog->num("weeks", 1); if (weeks < 1) weeks = 1;
        long long start = ParseDay(prog->str("start")); if (start == LLONG_MIN) start = t;
        long long since = std::max(0LL, t - start);
        r.weeks = weeks; r.week = (int)((since / 7) % weeks) + 1; r.cycle = (int)((since / 7) / weeks) + 1;
        if (const J* days = prog->get("days"); days && days->t == J::ARR && !days->a.empty()) {
            size_t idx = open ? (size_t)open->num("prog_day") : (size_t)(meta ? meta->num("pointer") : 0);
            idx %= days->a.size();
            r.next = W(days->a[idx].str("name"));
            if (const J* it = days->a[idx].get("items"); it && it->t == J::ARR) r.exercises = (int)it->a.size();
        }
    }
    if (meta) if (const J* e = meta->get("easy"); e && e->t == J::OBJ) { long long u = ParseDay(e->str("until")); r.easy = u != LLONG_MIN && t <= u; }
    r.trainToday = r.planned[r.todayWd];
    if (r.open || (r.trainToday && !r.doneToday)) { r.daysAhead = 0; r.nextWd = r.todayWd; }
    else for (int k = 1; k <= 7; k++) if (r.planned[(r.todayWd + k) % 7]) { r.daysAhead = k; r.nextWd = (r.todayWd + k) % 7; break; }

    // weight: the smoothed trend (trend.rs: exponential, alpha 0.10 per elapsed day)
    std::vector<std::pair<long long, float>> pts;
    for (auto& d : docs) if (d.kind == "weight") { long long n = ParseDay(d.day); if (n != LLONG_MIN && n <= t && d.data.num("kg") > 0) pts.push_back({ n, (float)d.data.num("kg") }); }
    std::sort(pts.begin(), pts.end());
    std::vector<std::pair<long long, float>> tr;
    if (!pts.empty()) {
        float v = pts[0].second; long long prev = pts[0].first;
        for (auto& [n, kg] : pts) { long long steps = std::max(1LL, n - prev); float a = 1 - std::pow(1 - 0.10f, (float)steps); v += a * (kg - v); prev = n; tr.push_back({ n, v }); }
        r.lastKg = pts.back().second; r.lastDay = W(FmtDay(pts.back().first)); r.trendKg = tr.back().second;
        float ref = tr.front().second;
        for (auto& [n, v2] : tr) if (n <= tr.back().first - 7) { ref = v2; r.hasWeek = true; }
        r.trend7 = tr.back().second - ref;
        // one value per day for the sparkline (gaps carry the last value)
        size_t j = 0; float cur = tr.front().second;
        for (long long n = t - 29; n <= t; n++) { while (j < tr.size() && tr[j].first <= n) cur = tr[j++].second; if (n >= tr.front().first) r.trend.push_back(cur); }
    }
    // food today and the targets (food.rs targets(): Mifflin-St Jeor, then the diary + trend once there is enough)
    float kg = tr.empty() ? (float)prof->num("weight_kg", 70) : tr.back().second, cm = (float)prof->num("height_cm", 170);
    bool female = prof->str("sex") == "female";
    float age = (float)(now.wYear - (int)prof->num("birth_year", now.wYear - 30));
    float bmr = 10 * kg + 6.25f * cm - 5 * age + (female ? -161.f : 5.f);
    float act = nDays <= 1 ? 1.3f : nDays <= 3 ? 1.4f : nDays <= 5 ? 1.5f : 1.6f;
    float formula = bmr * act, spend = formula;
    std::map<long long, float> eatenBy;
    for (auto& d : docs) if (d.kind == "eat") {
        const J* f = d.data.get("food"); if (!f) continue;
        float k = (float)d.data.num("grams") / 100.f;
        long long n = ParseDay(d.day);
        if (d.day == today) { r.kcal += (float)f->num("kcal") * k; r.protein += (float)f->num("p") * k; }
        if (n != LLONG_MIN) eatenBy[n] += (float)f->num("kcal") * k;
    }
    {
        long long from = t - 21;
        std::vector<std::pair<long long, float>> recent; for (auto& x : tr) if (x.first >= from) recent.push_back(x);
        std::vector<float> full; for (auto& [n, kc] : eatenBy) if (n >= from && n <= t - 1 && kc >= 0.6f * bmr) full.push_back(kc);
        if (recent.size() >= 8 && full.size() >= 10 && recent.back().first - recent.front().first >= 14) {
            float perDay = (recent.back().second - recent.front().second) / (float)(recent.back().first - recent.front().first);
            float eaten = 0; for (float x : full) eaten += x; eaten /= full.size();
            spend = std::clamp(eaten - perDay * 7700.f, formula * 0.75f, formula * 1.25f);
            r.measured = true;
        }
    }
    std::string goal = prof->str("goal"), level = prof->str("level");
    float factor = goal == "fat_loss" ? 0.82f : goal == "strength" ? 1.05f : goal == "muscle" ? (level == "beginner" ? 1.12f : level == "intermediate" ? 1.08f : 1.05f) : 1.0f;
    float kcalT = spend * factor;
    if (spend - kcalT > 500) kcalT = spend - 500;
    kcalT = std::max(kcalT, bmr);
    float m2 = (cm / 100) * (cm / 100), pmass = kg / m2 >= 30 ? 25 * m2 : kg;
    r.kcalT = std::round(kcalT / 10) * 10;
    r.proteinT = std::round((goal == "fat_loss" || goal == "recomp" ? 2.0f : 1.8f) * pmass);
    r.ok = true;
    {   // one line in shell.log whenever the numbers change (what the widget shows, to compare with the app)
        static std::wstring last;
        wchar_t b[512];
        swprintf_s(b, L"widgets: Гарт: %ls (%ls, %d вправ) daysAhead=%d open=%d, тиждень %d/%d, %d тренувань; %.0f/%.0f ккал, %.0f/%.0f г білка%ls; вага %.1f (тренд %.1f, %+.1f за 7 дн)",
                   r.next.c_str(), r.split.c_str(), r.exercises, r.daysAhead, (int)r.open, r.week, r.weeks, r.total, r.kcal, r.kcalT, r.protein, r.proteinT,
                   r.measured ? L" (виміряно)" : L"", r.lastKg, r.trendKg, r.trend7);
        if (last != b) { last = b; Log(L"%ls", b); }
    }
    std::lock_guard<std::mutex> l(g_mx);
    g_gart = r;
}

// ---------------------------------------------------------------- downloads
struct Prev { ULONGLONG bytes = 0, t = 0; double speed = 0; };
std::map<std::wstring, Prev> g_prev;  // key -> last size (speed = delta)

double Speed(const std::wstring& key, ULONGLONG bytes) {
    ULONGLONG now = GetTickCount64();
    auto& p = g_prev[key];
    if (p.t && now > p.t && bytes >= p.bytes) {
        double inst = (bytes - p.bytes) * 1000.0 / (now - p.t);
        p.speed = p.speed ? p.speed * 0.5 + inst * 0.5 : inst;
    }
    p.bytes = bytes; p.t = now;
    return p.speed;
}

std::wstring SteamDir() {
    wchar_t v[MAX_PATH] = {}; DWORD cb = sizeof(v);
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Valve\\Steam", L"SteamPath", RRF_RT_REG_SZ, nullptr, v, &cb) != ERROR_SUCCESS) return L"";
    std::wstring s = v; for (auto& c : s) if (c == L'/') c = L'\\';
    return s;
}
// "key"  "value" pairs of a Valve text file (flat: the nesting does not matter for what we read)
std::vector<std::pair<std::string, std::string>> Vdf(const std::wstring& file) {
    std::vector<std::pair<std::string, std::string>> out;
    FILE* f = nullptr;
    if (_wfopen_s(&f, file.c_str(), L"rb") || !f) return out;
    std::string s; char buf[8192]; size_t n;
    while ((n = fread(buf, 1, sizeof(buf), f)) > 0 && s.size() < (4 << 20)) s.append(buf, n);
    fclose(f);
    std::vector<std::string> line;
    for (size_t i = 0; i < s.size();) {
        if (s[i] == '"') {
            std::string t; i++;
            while (i < s.size() && s[i] != '"') { if (s[i] == '\\' && i + 1 < s.size()) i++; t += s[i++]; }
            i++;
            line.push_back(std::move(t));
        } else {
            if (s[i] == '\n') { if (line.size() == 2) out.emplace_back(line[0], line[1]); line.clear(); }
            i++;
        }
    }
    if (line.size() == 2) out.emplace_back(line[0], line[1]);
    return out;
}

struct Acf { FILETIME stamp{}; std::wstring name; ULONGLONG got = 0, total = 0; int flags = 0; };
std::map<std::wstring, Acf> g_acf;

void Steam(std::vector<dadosmesa::Down>& out) {
    static std::vector<std::wstring> libs; static ULONGLONG libsAt = 0;
    std::wstring dir = SteamDir();
    if (dir.empty()) return;
    if (!libsAt || GetTickCount64() - libsAt > 5 * 60 * 1000) {
        libsAt = GetTickCount64(); libs.clear();
        for (auto& [k, v] : Vdf(dir + L"\\steamapps\\libraryfolders.vdf")) if (k == "path") { std::wstring p = W(v); for (auto& c : p) if (c == L'/') c = L'\\'; libs.push_back(p); }
        if (libs.empty()) libs.push_back(dir);
    }
    for (auto& lib : libs) {
        std::wstring apps = lib + L"\\steamapps\\";
        WIN32_FIND_DATAW fd;
        HANDLE fh = FindFirstFileW((apps + L"appmanifest_*.acf").c_str(), &fd);
        if (fh == INVALID_HANDLE_VALUE) continue;
        do {
            std::wstring f = apps + fd.cFileName;
            Acf& a = g_acf[f];
            if (CompareFileTime(&a.stamp, &fd.ftLastWriteTime) != 0) {
                a.stamp = fd.ftLastWriteTime;
                a.got = a.total = 0; a.flags = 0; a.name.clear();
                for (auto& [k, v] : Vdf(f)) {
                    if (k == "name" && a.name.empty()) a.name = W(v);
                    else if (k == "StateFlags") a.flags = atoi(v.c_str());
                    else if (k == "BytesDownloaded") a.got = _strtoui64(v.c_str(), nullptr, 10);
                    else if (k == "BytesToDownload") a.total = _strtoui64(v.c_str(), nullptr, 10);
                }
            }
            // an update queued or running (StateFlags 2 = update required, 1024 = update running) with bytes to go
            if (a.total > 0 && a.got < a.total && (a.flags & (2 | 1024))) {
                dadosmesa::Down d;
                d.app = L"Steam"; d.name = a.name.empty() ? fd.cFileName : a.name;
                d.progress = (float)((double)a.got / (double)a.total);
                d.speed = (a.flags & 1024) ? Speed(f, a.got) : 0;
                out.push_back(std::move(d));
            }
        } while (FindNextFileW(fh, &fd));
        FindClose(fh);
    }
}

void QBit(std::vector<dadosmesa::Down>& out) {
    auto kv = ReadKv(AppData() + L"\\qBittorrent\\qBittorrent.ini");
    if (kv[L"WebUI\\Enabled"] != L"true") return;  // widgets.cpp shows the speed from the tray tooltip instead
    int port = _wtoi(kv[L"WebUI\\Port"].c_str()); if (port <= 0) port = 8080;
    bool https = kv[L"WebUI\\HTTPS\\Enabled"] == L"true";
    Http h;
    h.ses = WinHttpOpen(L"WacOS-Widgets/1.0", WINHTTP_ACCESS_TYPE_NO_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!h.ses) return;
    WinHttpSetTimeouts(h.ses, 1000, 1000, 2000, 2000);
    h.con = WinHttpConnect(h.ses, L"127.0.0.1", (INTERNET_PORT)port, 0);
    DWORD st = 0; std::string body;
    // qBittorrent checks the Referer/Origin against the host for CSRF; a plain GET without them is accepted
    if (!h.con || !Get(h, L"/api/v2/torrents/info?filter=downloading", https, L"", st, body, nullptr, 2 << 20) || st != 200) return;
    J j;
    if (!ParseJson(body, j) || j.t != J::ARR) return;
    for (auto& t : j.a) {
        dadosmesa::Down d;
        d.app = L"qBittorrent"; d.name = W(t.str("name"));
        d.progress = (float)t.num("progress", -1); d.speed = t.num("dlspeed");
        std::string state = t.str("state");
        if (state == "pausedDL" || state == "stoppedDL") d.speed = 0;
        out.push_back(std::move(d));
    }
}

void Browsers(std::vector<dadosmesa::Down>& out) {
    PWSTR p = nullptr; std::wstring dir;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Downloads, 0, nullptr, &p))) { dir = p; CoTaskMemFree(p); }
    if (dir.empty()) return;
    FILETIME nowFt; GetSystemTimeAsFileTime(&nowFt);
    ULONGLONG now = ((ULONGLONG)nowFt.dwHighDateTime << 32) | nowFt.dwLowDateTime;
    for (const wchar_t* pat : { L"\\*.crdownload", L"\\*.part" }) {
        WIN32_FIND_DATAW fd;
        HANDLE fh = FindFirstFileW((dir + pat).c_str(), &fd);
        if (fh == INVALID_HANDLE_VALUE) continue;
        do {
            ULONGLONG wt = ((ULONGLONG)fd.ftLastWriteTime.dwHighDateTime << 32) | fd.ftLastWriteTime.dwLowDateTime;
            if (now > wt && now - wt > 120ull * 10000000ull) continue;  // not written for 2 minutes: an abandoned leftover
            std::wstring name = fd.cFileName;
            bool chromium = name.size() > 11 && !_wcsicmp(name.c_str() + name.size() - 11, L".crdownload");
            name.erase(name.size() - (chromium ? 11 : 5));
            if (chromium && name.rfind(L"Unconfirmed ", 0) == 0) name = L"…";
            ULONGLONG size = ((ULONGLONG)fd.nFileSizeHigh << 32) | fd.nFileSizeLow;
            dadosmesa::Down d;
            d.app = chromium ? L"Chromium" : L"Firefox";
            d.name = name;
            d.speed = Speed(dir + L"\\" + fd.cFileName, size);
            out.push_back(std::move(d));
        } while (FindNextFileW(fh, &fd));
        FindClose(fh);
    }
}

bool SameDowns(const std::vector<dadosmesa::Down>& a, const std::vector<dadosmesa::Down>& b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); i++)
        if (a[i].name != b[i].name || std::fabs(a[i].progress - b[i].progress) > 0.001f || std::fabs(a[i].speed - b[i].speed) > 1024) return false;
    return true;
}

void Worker() {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    for (;;) {
        ULONGLONG now = GetTickCount64();
        if (now >= g_powerAt.load()) {
            FetchPower();
            bool pending = false;
            { std::lock_guard<std::mutex> l(g_mx); for (auto& [k, w] : g_want) if (now < w.until) pending = true; }
            g_powerAt = GetTickCount64() + (pending ? 2500 : 30000);  // an outlet command waiting: look again soon
            { std::lock_guard<std::mutex> l(g_mx); static std::wstring lastErr = L"-"; if (g_power.error != lastErr) { lastErr = g_power.error; Log(L"widgets: Power Hub %ls (%zu estações)", g_power.ok ? L"ok" : g_power.configured ? g_power.error.c_str() : L"sem powerhub.txt", g_power.st.size()); } }
            Changed();
        }
        {
            std::vector<dadosmesa::Down> d;
            Steam(d); QBit(d); Browsers(d);
            bool changed;
            size_t before;
            { std::lock_guard<std::mutex> l(g_mx); changed = !SameDowns(d, g_downs); before = g_downs.size(); g_downs = d; }
            if (d.size() != before) {
                std::wstring list;
                for (auto& x : d) list += (list.empty() ? L"" : L", ") + x.app + L": " + x.name;
                Log(L"widgets: downloads %zu%ls%ls", d.size(), d.empty() ? L"" : L" — ", list.c_str());
            }
            if (changed) Changed();
        }
        {   // Гарт: when its database changed, else once a minute (the day, "today" and the week move on)
            ULONGLONG stamp = GartStamp(), t2 = GetTickCount64();
            if (stamp != g_gartStamp || !g_gartAt || t2 - g_gartAt > 60000) {
                g_gartStamp = stamp; g_gartAt = t2;
                FetchGart();
                Changed();
            }
        }
        WaitForSingleObject(g_wake, 2000);  // SetOutlet wakes it
    }
}

}  // namespace

void dadosmesa::Start(HWND notify, UINT msg) {
    g_notify = notify; g_msg = msg;
    if (g_started.exchange(true)) return;
    g_wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    std::thread(Worker).detach();
}
dadosmesa::Power dadosmesa::PowerNow() {
    std::lock_guard<std::mutex> l(g_mx);
    dadosmesa::Power p = g_power;
    ULONGLONG now = GetTickCount64();
    for (auto it = g_want.begin(); it != g_want.end();) {
        Want& w = it->second;
        bool live = now < w.until, failed = now < w.failUntil;
        if (!live && !failed) { it = g_want.erase(it); continue; }
        bool confirmed = false;
        for (auto& o : p.outlets) {
            if (o.sn + L"|" + o.key != it->first) continue;
            if (failed) o.failed = true;
            else if (o.on == w.on) confirmed = true;
            else { o.on = w.on; o.pending = true; }
        }
        if (confirmed) it = g_want.erase(it); else ++it;
    }
    return p;
}

// The owner clicked an outlet in the widget (the widget asks again before turning one off): POST /v1/control on its
// own thread, the server sends it to the station and writes it in the action log as coming from this PC.
void dadosmesa::SetOutlet(const std::wstring& sn, const std::wstring& key, bool on) {
    {
        std::lock_guard<std::mutex> l(g_mx);
        Want& w = g_want[sn + L"|" + key];
        w.on = on ? 1 : 0; w.until = GetTickCount64() + 25000; w.failUntil = 0;
    }
    Changed();
    std::thread([sn, key, on] {
        Hub c; OpenHub(c);
        DWORD st = 0; std::string body;
        std::string data = "{\"sn\":\"" + std::string(sn.begin(), sn.end()) + "\",\"key\":\"" + std::string(key.begin(), key.end()) +
                           "\",\"value\":" + (on ? "1" : "0") + ",\"who\":\"ПК · віджет WacOS\"}";
        bool ok = c.configured && c.error.empty() && PostJson(c.h, c.base + L"/v1/control", c.secure, c.auth, data, st, body) && (st == 204 || st == 200);
        Log(L"widgets: Power Hub: %ls %ls -> %ls: %ls (HTTP %lu %hs)", sn.c_str(), key.c_str(), on ? L"on" : L"off", ok ? L"ok" : L"falhou",
            st, body.substr(0, 160).c_str());
        if (!ok) {
            std::lock_guard<std::mutex> l(g_mx);
            Want& w = g_want[sn + L"|" + key];
            w.until = 0; w.failUntil = GetTickCount64() + 6000;
        }
        g_powerAt = GetTickCount64() + (ok ? 1500 : 0);
        if (g_wake) SetEvent(g_wake);
        Changed();
    }).detach();
}
dadosmesa::Gart dadosmesa::GartNow() { std::lock_guard<std::mutex> l(g_mx); return g_gart; }
std::vector<dadosmesa::Down> dadosmesa::DownloadsNow() { std::lock_guard<std::mutex> l(g_mx); return g_downs; }
