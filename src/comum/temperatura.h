// Unidade da temperatura (issues #247 e #264): ajustes.txt temperatura=auto|c|f.
// Automático segue a região do Windows, como o Mac: sistema de medidas dos EUA (LOCALE_IMEASURE = 1) em Fahrenheit,
// o resto em Celsius. A previsão continua vindo e ficando guardada em Celsius; só o número mostrado muda.
#pragma once
#include <windows.h>
#include <string>

namespace temperatura {

inline bool Fahrenheit(const std::wstring& ajuste) {
    if (ajuste == L"f") return true;
    if (ajuste == L"c") return false;
    DWORD m = 0;
    if (!GetLocaleInfoEx(LOCALE_NAME_USER_DEFAULT, LOCALE_IMEASURE | LOCALE_RETURN_NUMBER, (LPWSTR)&m, sizeof(m) / sizeof(wchar_t))) return false;
    if (m != 1) return false;
    // Issue #328: muita gente fora dos EUA usa o formato "Inglês (Estados Unidos)" no Windows, e o Automático mostrava
    // Fahrenheit na Eslováquia e no Vietnã. Com o local do Windows (Configurações > Hora e idioma > Região) fora dos
    // países que usam Fahrenheit, fica em Celsius; sem local conhecido, segue o sistema de medidas como antes.
    wchar_t geo[8] = {};
    if (GetUserDefaultGeoName(geo, 8) > 1) {
        static const wchar_t* F[] = { L"US", L"PR", L"GU", L"VI", L"AS", L"MP", L"UM", L"LR", L"BS", L"BZ", L"KY", L"PW", L"FM", L"MH" };
        for (auto c : F) if (!_wcsicmp(geo, c)) return true;
        return false;
    }
    return true;
}

inline float Mostra(float celsius, bool f) { return f ? celsius * 9.f / 5.f + 32.f : celsius; }

}  // namespace temperatura
