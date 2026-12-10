// Sombra do Mac nas janelas que a MacJanela.dll não trata (Chrome, Discord, Claude, VS Code, apps da
// loja...): o Shell põe uma janela de sombra logo abaixo de cada uma e a move junto (eventos do Windows).
// As tratadas pela DLL têm a própria sombra, dentro do programa, que acompanha sem atraso.
#include "shell.h"
#include "../comum/sombra.h"
#include "../comum/jogos.h"
#include <map>
#include <memory>

namespace {

std::map<HWND, std::unique_ptr<sombra::Sombra>> g_s;
HWINEVENTHOOK g_hooks[4];
UINT_PTR g_sweep;
// 12/2026, "a trace stays where the window was": in game mode the position hook is gone (jogo.cpp), so a window moved
// then left its shadow behind until the focus changed. Unreal Editor counts as a game and is open all day here.
// g_at: where each owner was at its shadow's last update (the sweep compares); g_moving: the window being dragged or
// resized, whose shadow a timer walks while there is no position hook.
std::map<HWND, RECT> g_at;
HWND g_moving;
UINT_PTR g_follow;

// issue #136: jogos que mexem na própria janela (Rhythm Doctor, Windowkill) deixavam a sombra para trás: no Modo Jogo
// o gancho de posição sai, e ela parava de seguir. Janela de jogo não ganha a sombra do Shell (as mesmas regras da DLL
// das barras: classe de motor de jogo ou programa de jogo). O programa é conferido uma vez por processo.
bool DeJogo(HWND h, const wchar_t* cls) {
    if (jogos::ClasseDeJogo(cls)) return true;
    static std::map<DWORD, bool> cache;
    DWORD pid = 0; GetWindowThreadProcessId(h, &pid);
    auto it = cache.find(pid);
    if (it != cache.end()) return it->second;
    bool jogo = false;
    if (HANDLE ph = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid)) {
        wchar_t p[MAX_PATH]; DWORD n = MAX_PATH;
        if (QueryFullProcessImageNameW(ph, 0, p, &n)) jogo = jogos::ProgramaDeJogo(p);
        CloseHandle(ph);
    }
    if (cache.size() > 500) cache.clear();
    cache[pid] = jogo;
    return jogo;
}

bool Eligible(HWND h) {
    if (!IsWindow(h) || GetAncestor(h, GA_ROOT) != h || !IsWindowVisible(h) || IsIconic(h) || IsZoomed(h)) return false;
    if (apps::IsShellWindow(h) || GetPropW(h, L"MacJanela")) return false;  // nossas e as da DLL (têm sombra própria)
    LONG st = GetWindowLongW(h, GWL_STYLE), ex = GetWindowLongW(h, GWL_EXSTYLE);
    if ((ex & WS_EX_TOOLWINDOW) || (ex & WS_EX_LAYERED) || (ex & WS_EX_TRANSPARENT)) return false;
    if (!(st & WS_THICKFRAME) && (st & WS_CAPTION) != WS_CAPTION) return false;  // só janelas "de verdade"
    DWORD cloaked = 0;
    DwmGetWindowAttribute(h, DWMWA_CLOAKED, &cloaked, sizeof(cloaked));
    if (cloaked || GetWindowTextLengthW(h) == 0) return false;
    wchar_t cls[64]; GetClassNameW(h, cls, 64);
    if (mesa::IsDeskClass(cls)) return false;
    if (DeJogo(h, cls)) return false;
    for (auto c : { L"Shell_TrayWnd", L"ArquivosJanela", L"AjustesJanela", L"MonitorAtividadeJanela", L"TerminalMacJanela", L"CalculadoraJanela", L"NotasJanela", L"NotasRapidaJanela", L"MacJanelaBarra" })
        if (!wcscmp(cls, c)) return false;
    RECT r; GetWindowRect(h, &r);
    return r.right - r.left >= 200 && r.bottom - r.top >= 120;
}

bool Active(HWND h) { HWND f = GetForegroundWindow(); return f && GetAncestor(f, GA_ROOTOWNER) == GetAncestor(h, GA_ROOTOWNER); }

using Iter = std::map<HWND, std::unique_ptr<sombra::Sombra>>::iterator;
Iter Drop(Iter it) {
    it->second->Destroy();
    g_at.erase(it->first);
    return g_s.erase(it);
}
void Sync(Iter it) {
    it->second->tahoe = liquid::On(); it->second->dark = ui::Dark();  // Tahoe: sombra medida no macOS 26
    it->second->Update(Active(it->first));
    GetWindowRect(it->first, &g_at[it->first]);
}

void Handle(HWND h) {
    auto it = g_s.find(h);
    if (!Eligible(h)) {
        if (it != g_s.end()) Drop(it);
        return;
    }
    if (it == g_s.end()) {
        auto s = std::make_unique<sombra::Sombra>();
        if (!s->Create(h, shell::inst, L"ShellSombra")) return;
        it = g_s.emplace(h, std::move(s)).first;
    }
    Sync(it);
}

void UpdateAll() {
    for (auto it = g_s.begin(); it != g_s.end();) {
        if (!Eligible(it->first)) { it = Drop(it); continue; }
        Sync(it);
        ++it;
    }
}

// The owner moved since its shadow's last update? (cheap: one GetWindowRect)
bool Moved(HWND h) {
    RECT r;
    auto at = g_at.find(h);
    return GetWindowRect(h, &r) && (at == g_at.end() || !EqualRect(&r, &at->second));
}
void StopFollow() {
    if (g_follow) { KillTimer(nullptr, g_follow); g_follow = 0; }
    g_moving = nullptr;
}
void CALLBACK Follow(HWND, UINT, UINT_PTR, DWORD) {
    auto it = g_moving ? g_s.find(g_moving) : g_s.end();
    // the drag ended without its event (the app closed or hung): the timer does not stay
    GUITHREADINFO gi{ sizeof(gi) };
    const bool inLoop = it != g_s.end() && IsWindow(g_moving) && GetGUIThreadInfo(GetWindowThreadProcessId(g_moving, nullptr), &gi) && (gi.flags & GUI_INMOVESIZE);
    if (!inLoop) { HWND h = g_moving; StopFollow(); if (h) Handle(h); return; }
    if (Moved(g_moving)) Sync(it);
}

void CALLBACK OnEvent(HWINEVENTHOOK, DWORD ev, HWND h, LONG obj, LONG child, DWORD, DWORD) {
    if (obj != OBJID_WINDOW || child != CHILDID_SELF || !h) return;
    if (ev == EVENT_SYSTEM_FOREGROUND) { Handle(h); UpdateAll(); return; }  // ativa/inativa e a ordem mudaram
    // Minimizing: at MINIMIZESTART the window may not be iconic yet, so Eligible() still said yes and the shadow stayed
    // where the window had been (12/2026, "a trace is left after minimizing"). Drop it right away.
    if (ev == EVENT_SYSTEM_MINIMIZESTART) {
        auto it = g_s.find(h);
        if (it != g_s.end()) Drop(it);
        return;
    }
    if (ev == EVENT_OBJECT_DESTROY) {
        auto it = g_s.find(h);
        if (it != g_s.end()) Drop(it);
        if (h == g_moving) StopFollow();
        return;
    }
    // A window is being dragged or resized. With the position hook on, every step arrives by itself; in game mode it
    // does not, and a timer walks the shadow for as long as the drag lasts.
    if (ev == EVENT_SYSTEM_MOVESIZESTART) {
        StopFollow();
        if (jogo::Ativo() && g_s.count(h)) { g_moving = h; g_follow = SetTimer(nullptr, 0, 10, Follow); }
        return;
    }
    if (ev == EVENT_SYSTEM_MOVESIZEEND) {
        if (h == g_moving) StopFollow();
        Handle(h);
        return;
    }
    if (GetAncestor(h, GA_ROOT) != h) return;
    Handle(h);
}

}  // namespace

void sombras::Start() {
    if (shell::Setting(L"sombras_mac", L"1") != L"1") return;
    DWORD f = WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS;
    g_hooks[0] = SetWinEventHook(EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND, nullptr, OnEvent, 0, 0, f);
    g_hooks[1] = SetWinEventHook(EVENT_SYSTEM_MINIMIZESTART, EVENT_SYSTEM_MINIMIZEEND, nullptr, OnEvent, 0, 0, f);
    g_hooks[2] = SetWinEventHook(EVENT_OBJECT_DESTROY, EVENT_OBJECT_HIDE, nullptr, OnEvent, 0, 0, f);  // destruir, mostrar, esconder
    g_hooks[3] = SetWinEventHook(EVENT_SYSTEM_MOVESIZESTART, EVENT_SYSTEM_MOVESIZEEND, nullptr, OnEvent, 0, 0, f);  // a drag starts / ends
    jogo::GanchoPosicao(OnEvent, f);  // sai no modo jogo (jogo.cpp)
    // sweep: a shadow whose window is gone, hidden or minimized goes away even if its event was missed (game mode
    // removes the position hook), and one whose window moved without a drag (snapped, moved by its own program) goes
    // after it. Faster in game mode, where nothing else tells.
    if (!g_sweep) g_sweep = SetTimer(nullptr, 0, 250, [](HWND, UINT, UINT_PTR, DWORD) {
        static int n;
        const bool jogoOn = jogo::Ativo();
        if (!jogoOn && ++n % 6) return;  // 1,5 s as before
        for (auto it = g_s.begin(); it != g_s.end();) {
            HWND w = it->first;
            if (!IsWindow(w) || !IsWindowVisible(w) || IsIconic(w)) { it = Drop(it); continue; }
            if (w != g_moving && Moved(w)) Sync(it);
            ++it;
        }
    });
    EnumWindows([](HWND h, LPARAM) -> BOOL { Handle(h); return TRUE; }, 0);
}

void sombras::Stop() {
    for (auto& hk : g_hooks) if (hk) { UnhookWinEvent(hk); hk = nullptr; }
    jogo::SoltarPosicao(OnEvent);
    if (g_sweep) { KillTimer(nullptr, g_sweep); g_sweep = 0; }
    StopFollow();
    for (auto& [h, s] : g_s) s->Destroy();
    g_s.clear();
    g_at.clear();
}
