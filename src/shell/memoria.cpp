// Memória como no macOS. Três partes:
//
// 1. Pressão de memória (comum/pressao.h, a mesma conta do Monitor de Atividade). A cada 2 s o Shell mede;
//    quando sobe para amarelo ele faz o que o Mac faz com a "memória descartável": solta o que dá para
//    refazer depois (cache da GPU dos três dispositivos D3D do Shell, páginas paradas do próprio Shell, da
//    Captura de Tela residente, do Finder reserva e dos apps em soneca; o Windows comprime essas páginas ou
//    as guarda em espera, sem perder nada). No vermelho abre a janela "Forçar Encerrar" no modo de memória
//    ("Seu sistema ficou sem memória para aplicativos"), no máximo uma vez a cada 10 minutos; quem encerra
//    é sempre o usuário, pelo botão.
//
// 2. App Nap (Soneca de Apps): um programa com janelas, mas nenhuma delas à vista (todas minimizadas, em
//    outra mesa ou cobertas por outras janelas) há 30 s, entra no modo eficiência do Windows (EcoQoS:
//    processador mais lento e timers agrupados, como o App Nap). Volta ao normal na hora em que alguma
//    janela dele aparece ou vem para a frente. Ficam de fora: o que está tocando ou gravando som, o
//    próprio Shell, o Explorador, programas elevados (o Windows não deixa) e a lista app_nap_excluir do
//    ajustes.txt (nomes de exe separados por vírgula; * no fim vale como prefixo; o padrão deixa de fora
//    Ableton, AudioCore, o agente de trabalho Insightful/Workpuls e o app do Claude). Nada é gravado no
//    sistema: o estado de antes de cada programa é guardado e devolvido quando ele acorda ou quando o
//    Shell sai. Ajustes > Bateria > "Soneca de Apps" (app_nap=1, padrão) liga e desliga.
//
// 3. Páginas paradas dos ajudantes do Shell: a Captura de Tela residente e o Finder reserva ficam escondidos
//    esperando; a cada 5 minutos as páginas deles vão para a memória comprimida (o Mac faz isso com o que
//    está ocioso). Ao serem usados, voltam da RAM sem ler o disco.
#include "shell.h"
#include "../comum/pressao.h"
#include "../comum/nomes.h"
#include <dwmapi.h>
#include <tlhelp32.h>
#include <mmdeviceapi.h>
#include <audiopolicy.h>
#include <d3d11.h>
#include <dxgi1_3.h>
#include <algorithm>
#include <map>
#include <set>
#include <string>
#include <vector>

ID3D11Device* BackdropD3D();  // vidro real (backdrop.cpp)
ID3D11Device* GenioD3D();     // gênio (genio.cpp)

namespace {

const UINT_PTR T_MEM = 0x4D454D;
const DWORD NAP_AFTER = 30000;      // escondido há 30 s
const DWORD HELPERS_EVERY = 300000; // ajudantes: a cada 5 min

struct Nap {
    std::wstring exe;
    DWORD hiddenSince = 0;   // 0 = à vista
    DWORD retryAt = 0;       // a soneca falhou: só tenta de novo depois disso
    bool napped = false;
    PROCESS_POWER_THROTTLING_STATE before{};  // como estava antes da soneca
    bool hadBefore = false;
};

std::map<DWORD, Nap> g_procs;
HWINEVENTHOOK g_ev;
int g_level;
DWORD g_lastHelpers, g_startedAt;
IMMDeviceEnumerator* g_mm;

std::wstring Lower(std::wstring s) { for (auto& c : s) c = (wchar_t)towlower(c); return s; }

std::wstring ExeOf(DWORD pid) {
    std::wstring r;
    if (HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid)) {
        wchar_t p[MAX_PATH]; DWORD n = MAX_PATH;
        if (QueryFullProcessImageNameW(h, 0, p, &n)) { r = p; r = r.substr(r.find_last_of(L'\\') + 1); }
        CloseHandle(h);
    }
    return Lower(r);
}

// issue #116: o OpenProcess + QueryFullProcessImageName de cada PID com som se repetia a cada tique de 4 s.
// O nome do exe não muda enquanto o processo vive, então ele é guardado por PID (TTL de 2 min cobre o reuso
// de PID; um processo que morreu é apagado na próxima consulta, porque o OpenProcess falha).
const DWORD EXE_CACHE_MS = 120000;
std::map<DWORD, std::pair<std::wstring, DWORD>> g_exeCache;

std::wstring ExeOfCached(DWORD pid, DWORD now) {
    auto it = g_exeCache.find(pid);
    if (it != g_exeCache.end() && now - it->second.second < EXE_CACHE_MS) return it->second.first;
    std::wstring e = ExeOf(pid);
    if (!e.empty()) g_exeCache[pid] = { e, now };
    else if (it != g_exeCache.end()) g_exeCache.erase(it);
    return e;
}

bool NapOn() { return shell::Setting(L"app_nap", L"1") != L"0"; }

bool Excluded(const std::wstring& exe) {
    static const wchar_t* always[] = { L"wacosshell.exe", L"wacoswindow32host.exe", L"explorer.exe", L"dwm.exe", L"searchhost.exe",
                                       L"startmenuexperiencehost.exe", L"shellexperiencehost.exe", L"textinputhost.exe", L"applicationframehost.exe",
                                       L"lockapp.exe", L"taskmgr.exe", L"obs64.exe", L"obs32.exe" };
    for (auto* a : always) if (exe == a) return true;
    std::wstring list = Lower(shell::Setting(L"app_nap_excluir", L"ableton*,audiocore*,insightful*,workpuls*,claude.exe"));
    size_t i = 0;
    while (i <= list.size()) {
        size_t j = list.find(L',', i); if (j == std::wstring::npos) j = list.size();
        std::wstring one = list.substr(i, j - i);
        while (!one.empty() && one.front() == L' ') one.erase(0, 1);
        while (!one.empty() && one.back() == L' ') one.pop_back();
        if (!one.empty()) {
            if (one.back() == L'*') { if (exe.rfind(one.substr(0, one.size() - 1), 0) == 0) return true; }
            else if (exe == one || exe == one + L".exe") return true;
        }
        i = j + 1;
    }
    return false;
}

// quem está tocando ou gravando som agora (sessões de áudio ativas em qualquer saída ou entrada)
//
// issue #116: enumerar os dispositivos e ativar o IAudioSessionManager2 de cada um (a parte mais cara do
// tique) se repetia a cada 4 s com o mesmo resultado. Os gerentes ficam guardados por id de dispositivo e a
// lista só é refeita a cada 60 s (fone novo pode levar até 1 min para proteger o som; antes disso o app
// continua protegido pelos 30 s escondido do NAP_AFTER). As sessões continuam lidas a cada tique, então
// ligar/desligar o som é percebido na hora.
const DWORD AUDIO_DEVS_MS = 60000;
std::map<std::wstring, IAudioSessionManager2*> g_audioMan;
DWORD g_audioDevsAt;

void AudioDevices() {
    for (auto& [_, m] : g_audioMan) m->Release();
    g_audioMan.clear();
    if (!g_mm) CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&g_mm));
    if (!g_mm) return;
    for (EDataFlow flow : { eRender, eCapture }) {
        IMMDeviceCollection* col = nullptr;
        if (FAILED(g_mm->EnumAudioEndpoints(flow, DEVICE_STATE_ACTIVE, &col)) || !col) continue;
        UINT n = 0; col->GetCount(&n);
        for (UINT d = 0; d < n; d++) {
            IMMDevice* dev = nullptr;
            if (FAILED(col->Item(d, &dev)) || !dev) continue;
            LPWSTR id = nullptr;
            if (SUCCEEDED(dev->GetId(&id)) && id) {
                if (!g_audioMan.count(id)) {
                    IAudioSessionManager2* man = nullptr;
                    if (SUCCEEDED(dev->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr, (void**)&man)) && man) g_audioMan[id] = man;
                }
                CoTaskMemFree(id);
            }
            dev->Release();
        }
        col->Release();
    }
}

std::set<DWORD> AudioPids(DWORD now) {
    std::set<DWORD> r;
    if (!g_mm || !g_audioDevsAt || now - g_audioDevsAt > AUDIO_DEVS_MS) { AudioDevices(); g_audioDevsAt = now; }
    for (auto& [_, man] : g_audioMan) {
        IAudioSessionEnumerator* en = nullptr;
        if (FAILED(man->GetSessionEnumerator(&en)) || !en) continue;
        int cnt = 0; en->GetCount(&cnt);
        for (int s = 0; s < cnt; s++) {
            IAudioSessionControl* c = nullptr;
            if (FAILED(en->GetSession(s, &c)) || !c) continue;
            AudioSessionState st;
            IAudioSessionControl2* c2 = nullptr;
            if (SUCCEEDED(c->GetState(&st)) && st == AudioSessionStateActive && SUCCEEDED(c->QueryInterface(IID_PPV_ARGS(&c2))) && c2) {
                DWORD pid = 0; c2->GetProcessId(&pid);
                if (pid) r.insert(pid);
            }
            if (c2) c2->Release();
            c->Release();
        }
        en->Release();
    }
    return r;
}

bool SetThrottle(DWORD pid, bool on, Nap& n) {
    HANDLE h = OpenProcess(PROCESS_SET_INFORMATION | PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_SET_QUOTA, FALSE, pid);
    if (!h) return false;
    bool ok;
    if (on) {
        PROCESS_POWER_THROTTLING_STATE cur{ PROCESS_POWER_THROTTLING_CURRENT_VERSION };
        n.hadBefore = GetProcessInformation(h, ProcessPowerThrottling, &cur, sizeof(cur)) != FALSE;
        n.before = cur;
        if (n.hadBefore && (cur.StateMask & PROCESS_POWER_THROTTLING_EXECUTION_SPEED)) { CloseHandle(h); return false; }  // já se cuida sozinho
        PROCESS_POWER_THROTTLING_STATE s{ PROCESS_POWER_THROTTLING_CURRENT_VERSION };
        s.ControlMask = s.StateMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED | PROCESS_POWER_THROTTLING_IGNORE_TIMER_RESOLUTION;
        ok = SetProcessInformation(h, ProcessPowerThrottling, &s, sizeof(s)) != FALSE;
    } else {
        PROCESS_POWER_THROTTLING_STATE s{ PROCESS_POWER_THROTTLING_CURRENT_VERSION };  // 0/0 = o Windows decide
        if (n.hadBefore) { s.ControlMask = n.before.ControlMask; s.StateMask = n.before.StateMask; }
        ok = SetProcessInformation(h, ProcessPowerThrottling, &s, sizeof(s)) != FALSE;
    }
    CloseHandle(h);
    return ok;
}

void Wake(DWORD pid, const wchar_t* why) {
    auto it = g_procs.find(pid);
    if (it == g_procs.end()) return;
    it->second.hiddenSince = 0;
    if (!it->second.napped) return;
    SetThrottle(pid, false, it->second);
    it->second.napped = false;
    Log(L"memoria: %ls acordou (%ls)", it->second.exe.c_str(), why);
}

void Trim(DWORD pid) {
    if (HANDLE h = OpenProcess(PROCESS_SET_QUOTA | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid)) {
        SetProcessWorkingSetSizeEx(h, (SIZE_T)-1, (SIZE_T)-1, 0);
        CloseHandle(h);
    }
}

void TrimGpu(ID3D11Device* d) {
    if (!d) return;
    IDXGIDevice3* dx = nullptr;
    if (SUCCEEDED(d->QueryInterface(IID_PPV_ARGS(&dx))) && dx) { dx->Trim(); dx->Release(); }
}

bool Covered(HRGN covered, const RECT& r) {
    HRGN me = CreateRectRgnIndirect(&r);
    int k = CombineRgn(me, me, covered, RGN_DIFF);
    DeleteObject(me);
    return k == NULLREGION;
}

// janelas por processo, de cima para baixo: quem tem alguma janela à vista
struct Scan { std::map<DWORD, bool> any, visible; HRGN covered; RECT desk; DWORD self; };

BOOL CALLBACK ScanWin(HWND h, LPARAM l) {
    Scan& s = *(Scan*)l;
    if (!IsWindowVisible(h)) return TRUE;
    BOOL cloaked = FALSE; DwmGetWindowAttribute(h, DWMWA_CLOAKED, &cloaked, sizeof(cloaked));
    LONG st = GetWindowLongW(h, GWL_STYLE), ex = GetWindowLongW(h, GWL_EXSTYLE);
    DWORD pid = 0; GetWindowThreadProcessId(h, &pid);
    if (pid == s.self) return TRUE;  // a barra, o Dock e os painéis do Shell não cobrem nada
    bool app = (st & WS_CAPTION) == WS_CAPTION || (ex & WS_EX_APPWINDOW);
    if (ex & WS_EX_TOOLWINDOW) app = false;
    bool iconic = IsIconic(h) != FALSE;
    RECT r{};
    if (FAILED(DwmGetWindowAttribute(h, DWMWA_EXTENDED_FRAME_BOUNDS, &r, sizeof(r)))) GetWindowRect(h, &r);
    RECT on{};
    bool onScreen = IntersectRect(&on, &r, &s.desk) != FALSE;
    if (app) {
        s.any[pid];
        if (!cloaked && !iconic && onScreen && !Covered(s.covered, on)) s.visible[pid] = true;
    }
    // cobre o que está atrás: janelas normais e opacas (as de clique atravessado e as transparentes não)
    if (!cloaked && !iconic && onScreen && !((ex & WS_EX_LAYERED) && (ex & WS_EX_TRANSPARENT)) && (r.right - r.left) > 80 && (r.bottom - r.top) > 80) {
        HRGN add = CreateRectRgnIndirect(&on);
        CombineRgn(s.covered, s.covered, add, RGN_OR);
        DeleteObject(add);
    }
    return TRUE;
}

void NapTick(DWORD now) {
    if (!NapOn()) {
        for (auto& [pid, n] : g_procs) if (n.napped) { SetThrottle(pid, false, n); n.napped = false; }
        g_procs.clear();
        return;
    }
    Scan s{};
    s.self = GetCurrentProcessId();
    s.covered = CreateRectRgn(0, 0, 0, 0);
    s.desk = { GetSystemMetrics(SM_XVIRTUALSCREEN), GetSystemMetrics(SM_YVIRTUALSCREEN),
               GetSystemMetrics(SM_XVIRTUALSCREEN) + GetSystemMetrics(SM_CXVIRTUALSCREEN), GetSystemMetrics(SM_YVIRTUALSCREEN) + GetSystemMetrics(SM_CYVIRTUALSCREEN) };
    EnumWindows(ScanWin, (LPARAM)&s);
    DeleteObject(s.covered);
    DWORD fgPid = 0; GetWindowThreadProcessId(GetForegroundWindow(), &fgPid);
    std::set<DWORD> audio = AudioPids(now);

    // processos que sumiram (ou ficaram sem janela: Discord e Spotify fechados para a bandeja continuam rodando).
    // Em soneca, acordam antes de sair da lista: sem isso o modo de eficiência ficava ligado para sempre e o app
    // reaberto pela bandeja seguia lento (o Wake da frente não o achava mais na lista)
    for (auto it = g_procs.begin(); it != g_procs.end();) {
        if (s.any.count(it->first)) { ++it; continue; }
        if (it->second.napped && SetThrottle(it->first, false, it->second)) Log(L"memoria: %ls acordou (sem janela)", it->second.exe.c_str());
        it = g_procs.erase(it);
    }

    // por programa, não por processo: o Chrome (Edge, Discord, Spotify...) toca o som num processo de áudio à parte e
    // desenha o vídeo em outro; só o da janela entrava em soneca e o YouTube tocando atrás de outra janela travava
    // (17/11/2026). Se qualquer processo do mesmo exe toca som ou está à vista, o programa inteiro fica acordado.
    std::set<std::wstring> soundExe, shownExe;
    for (DWORD a : audio) { std::wstring e = ExeOfCached(a, now); if (!e.empty()) soundExe.insert(Lower(e)); }
    for (auto& [pid, _] : s.any) {
        auto [it, fresh] = g_procs.try_emplace(pid);
        Nap& n = it->second;
        if (fresh) n.exe = ExeOf(pid);
        if (s.visible.count(pid) || pid == fgPid) shownExe.insert(Lower(n.exe));
    }
    for (auto& [pid, _] : s.any) {
        Nap& n = g_procs[pid];
        std::wstring le = Lower(n.exe);
        bool sound = audio.count(pid) || soundExe.count(le);
        bool awake = s.visible.count(pid) || pid == fgPid || shownExe.count(le) || sound || n.exe.empty() || Excluded(n.exe);
        if (awake) { if (n.napped) Wake(pid, sound ? L"som" : L"à vista"); n.hiddenSince = 0; continue; }
        if (!n.hiddenSince) n.hiddenSince = now ? now : 1;
        if (!n.napped && now - n.hiddenSince >= NAP_AFTER && (!n.retryAt || (int)(now - n.retryAt) >= 0)) {
            if (SetThrottle(pid, true, n)) { n.napped = true; Log(L"memoria: soneca para %ls (%u)", n.exe.c_str(), pid); }
            else n.retryAt = now + 600000;  // não deu (elevado ou já em eficiência): tenta de novo em 10 min
        }
    }
}

// O Dock e a barra não travam quando outro app come a RAM (pedido do usuário, 29/11/2026; log: 5 travadas de 1 s com 5%
// livre, uma delas um clique no Dock parado no driver de vídeo logo depois da limpeza). Três defesas:
//  - memória mínima garantida (SetProcessWorkingSetSizeEx com QUOTA_LIMITS_HARDWS_MIN_ENABLE): o Windows não tira do
//    Shell as primeiras N MB que ele usa (código, ícones, papel de parede), e passar o ponteiro no Dock não espera o
//    disco. A permissão (SeIncreaseWorkingSetPrivilege) vem com qualquer usuário. memoria_reservada=<MB> (padrão 200;
//    150 em PC de até 8 GB, 100 em até 4 GB; 0 desliga);
//  - prioridade do processador um pouco acima do normal (o modo jogo baixa, como antes) e a de memória normal;
//  - a placa de vídeo do Dock, da barra e do vidro real não é mais descartada na limpeza (o próximo desenho refazia
//    tudo no driver com a RAM no fim) e pede prioridade de GPU um pouco maior.
int ReservaMb() {
    std::wstring v = shell::Setting(L"memoria_reservada", L"");
    if (!v.empty()) return std::clamp(_wtoi(v.c_str()), 0, 1024);
    MEMORYSTATUSEX ms{ sizeof(ms) };
    GlobalMemoryStatusEx(&ms);
    double gb = ms.ullTotalPhys / (1024.0 * 1024 * 1024);
    return gb <= 4.5 ? 100 : gb <= 8.5 ? 150 : 200;
}
void ProtegeShell() {
    int mb = ReservaMb();
    HANDLE me = GetCurrentProcess();
    if (mb > 0) {
        SIZE_T mn = (SIZE_T)mb * 1024 * 1024, mx = (SIZE_T)std::max(mb * 4, 2048) * 1024 * 1024;
        if (SetProcessWorkingSetSizeEx(me, mn, mx, QUOTA_LIMITS_HARDWS_MIN_ENABLE | QUOTA_LIMITS_HARDWS_MAX_DISABLE))
            Log(L"memoria: %d MB do Shell garantidos na RAM (o Windows não leva para o disco)", mb);
        else Log(L"memoria: não deu para garantir %d MB na RAM (erro %lu)", mb, GetLastError());
    } else SetProcessWorkingSetSizeEx(me, (SIZE_T)-1, (SIZE_T)-1, QUOTA_LIMITS_HARDWS_MIN_DISABLE | QUOTA_LIMITS_HARDWS_MAX_DISABLE);
    MEMORY_PRIORITY_INFORMATION mp{ MEMORY_PRIORITY_NORMAL };
    SetProcessInformation(me, ProcessMemoryPriority, &mp, sizeof(mp));
    if (!jogo::Ativo()) SetPriorityClass(me, ABOVE_NORMAL_PRIORITY_CLASS);
}
void PrioridadeGpu(ID3D11Device* d) {  // +2 (de -7 a 7): na fila da placa, o Dock passa na frente dos apps
    if (!d) return;
    IDXGIDevice* dx = nullptr;
    if (SUCCEEDED(d->QueryInterface(IID_PPV_ARGS(&dx))) && dx) { dx->SetGPUThreadPriority(2); dx->Release(); }
}

void Purge(const wchar_t* why) {
    // a placa do Dock, da barra (ui) e do vidro real fica (ver acima); só o gênio, que se refaz a cada animação
    TrimGpu(GenioD3D());
    // As páginas do PRÓPRIO Shell ficam (antes saíam todas): com a RAM no fim (Ableton com 15 GB, 4% livre) elas iam
    // para o disco e a interface parava ~2 s no próximo desenho, buscando de volta o papel de parede da mesa
    // (sentinela: BitBlt em mesa.cpp, 27/11/2026). O Shell tem ~90 MB na RAM: soltar isso não salva ninguém.
    int n = 0;
    for (auto& [pid, p] : g_procs) if (p.napped) { Trim(pid); n++; }
    // ajudantes do Shell escondidos
    for (const wchar_t* cls : { L"SequoiaCapturaMsg" }) if (HWND w = FindWindowW(cls, nullptr)) { DWORD pid = 0; GetWindowThreadProcessId(w, &pid); Trim(pid); }
    if (HWND w = FindWindowW(L"ArquivosJanela", L"​ArquivosReserva")) { DWORD pid = 0; GetWindowThreadProcessId(w, &pid); Trim(pid); }
    Log(L"memoria: liberada (%ls; %d apps em soneca compactados)", why, n);
}

void HelpersTick(DWORD now) {
    if (now - g_startedAt < 90000 || now - g_lastHelpers < HELPERS_EVERY) return;
    g_lastHelpers = now;
    if (HWND w = FindWindowW(L"SequoiaCapturaMsg", nullptr)) { DWORD pid = 0; GetWindowThreadProcessId(w, &pid); Trim(pid); }
    if (HWND w = FindWindowW(L"ArquivosJanela", L"​ArquivosReserva")) { DWORD pid = 0; GetWindowThreadProcessId(w, &pid); Trim(pid); }
}

void CALLBACK Tick(HWND, UINT, UINT_PTR, DWORD) {
    DWORD now = GetTickCount();
    {   // a prioridade de GPU depois que os dispositivos existem (o do vidro real nasce depois)
        static ID3D11Device* feitos[2];
        ID3D11Device* ds[2] = { ui::D3D(), BackdropD3D() };
        for (int i = 0; i < 2; i++) if (ds[i] && ds[i] != feitos[i]) { PrioridadeGpu(ds[i]); feitos[i] = ds[i]; }
    }
    PressaoMemoria p = MedirPressao();
    if (p.nivel != g_level) {
        Log(L"memoria: pressão %ls (disponível %.0f%%, commit %.0f%%)", p.nivel == 2 ? L"crítica" : p.nivel == 1 ? L"alta" : L"normal", p.livre * 100, p.commit * 100);
        // no máximo uma limpeza por minuto (a não ser que vá para crítica): na beira do limite a pressão ia e voltava entre
        // alta e normal a cada 2 s e a limpeza repetia (3 vezes em 1 min), e cada uma deixa os apps lentos ao voltar
        static DWORD ultimaLimpeza;
        if (p.nivel > g_level && (p.nivel == 2 || !ultimaLimpeza || now - ultimaLimpeza >= 60000)) {
            ultimaLimpeza = now | 1;
            Purge(p.nivel == 2 ? L"pressão crítica" : L"pressão alta");
        }
        // 12/2026: the "out of memory" window (Force Quit opened by itself) is gone, the owner did not want it popping up.
        // The menu bar shows the memory in use and turns the figure red at this level (menubar.cpp, StatsOnBar).
        g_level = p.nivel;
    }
    static int k;
    if (++k % 2 == 0) NapTick(now);  // a cada 4 s
    HelpersTick(now);
}

void CALLBACK OnEvent(HWINEVENTHOOK, DWORD ev, HWND h, LONG obj, LONG, DWORD, DWORD) {
    if (obj != OBJID_WINDOW || !h || (ev != EVENT_SYSTEM_FOREGROUND && ev != EVENT_SYSTEM_MINIMIZEEND)) return;
    DWORD pid = 0; GetWindowThreadProcessId(h, &pid);
    if (pid) Wake(pid, L"veio para a frente");
}

}  // namespace

namespace memoria {

void Start() {
    g_startedAt = GetTickCount();
    g_level = MedirPressao().nivel;
    ProtegeShell();
    SetTimer(nullptr, T_MEM, 2000, Tick);
    g_ev = SetWinEventHook(EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_MINIMIZEEND, nullptr, OnEvent, 0, 0, WINEVENT_OUTOFCONTEXT | WINEVENT_SKIPOWNPROCESS);
    Log(L"memoria: ligado (pressão %ls; soneca de apps %ls)", g_level == 2 ? L"crítica" : g_level == 1 ? L"alta" : L"normal", NapOn() ? L"ligada" : L"desligada");
}

void Stop() {
    if (g_ev) { UnhookWinEvent(g_ev); g_ev = nullptr; }
    int n = 0;
    for (auto& [pid, p] : g_procs) if (p.napped) { SetThrottle(pid, false, p); p.napped = false; n++; }
    g_procs.clear();
    for (auto& [_, m] : g_audioMan) m->Release();
    g_audioMan.clear();
    g_audioDevsAt = 0;
    g_exeCache.clear();
    if (g_mm) { g_mm->Release(); g_mm = nullptr; }
    if (n) Log(L"memoria: %d apps acordados ao sair", n);
}

int Level() { return g_level; }

bool Napping(DWORD pid) { auto it = g_procs.find(pid); return it != g_procs.end() && it->second.napped; }

}  // namespace memoria
