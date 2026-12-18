// O Rich Presence do Discord (discord.hpp). Protocolo do cliente de PC, o mesmo das bibliotecas oficiais:
// cada mensagem é [op uint32][tamanho uint32][JSON em UTF-8]. op 0 = apresentação (com o ID do app), op 1 = comando,
// op 2 = fechar. Depois da apresentação o Discord responde READY, e cada SET_ACTIVITY tem uma resposta.
//
// Tudo numa thread própria: o cano pode demorar ou sumir (Discord fechado) e a janela não pode travar por isso.

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include "discord.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>

namespace Discord {
namespace {

// O app "Ranga YTM" no Discord Developer Portal (conta do Iordan). Não é segredo: é o que diz ao Discord de quem
// é o status, e o nome de lá é o que aparece em "Ouvindo ___".
constexpr char kClientId[] = "1583618145577336975";

std::wstring g_options;
std::atomic<bool> g_enabled{true}, g_running{false};
std::thread g_thread;
HANDLE g_wake = nullptr;

std::mutex g_lock;
Song g_song;          // o último estado da página
bool g_hasSong = false;
ULONGLONG g_songAt = 0; // quando g_song chegou (GetTickCount64)

HANDLE g_pipe = INVALID_HANDLE_VALUE;

// ---- JSON ----
std::string Utf8(const std::wstring& text) {
    if (text.empty()) return {};
    std::string out(WideCharToMultiByte(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr), '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()), out.data(), static_cast<int>(out.size()), nullptr, nullptr);
    return out;
}

// O Discord recusa o status inteiro se um texto passa de 128 bytes ou tem menos de 2: corta sem partir uma letra no
// meio e completa os curtos.
std::string Fit(const std::wstring& text, size_t limit = 128) {
    std::string out = Utf8(text);
    if (out.size() > limit) {
        size_t cut = limit - 3;
        while (cut > 0 && (static_cast<unsigned char>(out[cut]) & 0xC0) == 0x80) --cut;
        out = out.substr(0, cut) + "...";
    }
    while (!out.empty() && out.size() < 2) out += ' ';
    return out;
}

std::string Quote(const std::string& text) {
    std::string out = "\"";
    for (const char c : text) {
        switch (c) {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\n': out += "\\n"; break;
        case '\r': out += "\\r"; break;
        case '\t': out += "\\t"; break;
        default:
            if (static_cast<unsigned char>(c) < 0x20) {
                char hex[8];
                snprintf(hex, sizeof(hex), "\\u%04x", c);
                out += hex;
            } else out += c;
        }
    }
    return out + "\"";
}

// Teste: RANGA_YTM_DISCORD_LOG=<arquivo> guarda o que vai e o que o Discord responde.
void Log(const std::string& line) {
    const wchar_t* path = _wgetenv(L"RANGA_YTM_DISCORD_LOG");
    if (path == nullptr) return;
    if (FILE* file = _wfopen(path, L"ab")) {
        fwrite(line.data(), 1, line.size(), file);
        fputc('\n', file);
        fclose(file);
    }
}

// ---- O cano ----
void Close() {
    if (g_pipe != INVALID_HANDLE_VALUE) CloseHandle(g_pipe);
    g_pipe = INVALID_HANDLE_VALUE;
}

bool Send(uint32_t op, const std::string& json) {
    if (g_pipe == INVALID_HANDLE_VALUE) return false;
    std::string frame(8, '\0');
    const uint32_t size = static_cast<uint32_t>(json.size());
    memcpy(frame.data(), &op, 4);
    memcpy(frame.data() + 4, &size, 4);
    frame += json;
    Log("-> " + json);
    DWORD written = 0;
    if (!WriteFile(g_pipe, frame.data(), static_cast<DWORD>(frame.size()), &written, nullptr) || written != frame.size()) {
        Close();
        return false;
    }
    return true;
}

// Lê o que o Discord respondeu (sem ficar preso: só o que já chegou, esperando até `waitMs`). Devolve o último JSON.
// O Discord fechou o cano (saiu, ou recusou o que mandamos): fecha aqui também.
std::string Drain(DWORD waitMs) {
    std::string last;
    const ULONGLONG until = GetTickCount64() + waitMs;
    for (;;) {
        if (g_pipe == INVALID_HANDLE_VALUE) return last;
        DWORD available = 0;
        if (!PeekNamedPipe(g_pipe, nullptr, 0, nullptr, &available, nullptr)) {
            Close();
            return last;
        }
        if (available >= 8) {
            uint32_t header[2];
            DWORD got = 0;
            if (!ReadFile(g_pipe, header, 8, &got, nullptr) || got != 8 || header[1] > 64 * 1024) {
                Close();
                return last;
            }
            std::string body(header[1], '\0');
            DWORD done = 0;
            while (done < header[1]) {
                if (!ReadFile(g_pipe, body.data() + done, header[1] - done, &got, nullptr) || got == 0) {
                    Close();
                    return last;
                }
                done += got;
            }
            if (header[0] == 2) { // o Discord mandou fechar
                Close();
                return body;
            }
            Log("<- " + body);
            last = body;
            continue;
        }
        if (!last.empty() || GetTickCount64() >= until) return last;
        Sleep(20);
    }
}

bool Connect() {
    // O Discord abre o primeiro número livre de 0 a 9 (há quem rode o normal e o PTB juntos).
    for (int i = 0; i < 10 && g_pipe == INVALID_HANDLE_VALUE; ++i) {
        const std::wstring name = L"\\\\.\\pipe\\discord-ipc-" + std::to_wstring(i);
        g_pipe = CreateFileW(name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
    }
    if (g_pipe == INVALID_HANDLE_VALUE) return false;
    if (!Send(0, std::string("{\"v\":1,\"client_id\":\"") + kClientId + "\"}")) return false;
    const std::string ready = Drain(3000);
    if (ready.find("\"READY\"") == std::string::npos) {
        Close();
        return false;
    }
    return true;
}

int g_nonce = 0;

bool SetActivity(const std::string& activity) {
    const std::string json = "{\"cmd\":\"SET_ACTIVITY\",\"args\":{\"pid\":" + std::to_string(GetCurrentProcessId()) +
                             ",\"activity\":" + activity + "},\"nonce\":\"" + std::to_string(++g_nonce) + "\"}";
    if (!Send(1, json)) return false;
    Drain(1500);
    return g_pipe != INVALID_HANDLE_VALUE;
}

// A capa maior (a da página vem em 120 px; o Discord mostra o quadrado grande em ~100 px, mas amplia ao passar o mouse).
std::wstring BigArt(std::wstring art) {
    const size_t at = art.find(L"=w120-h120");
    if (at != std::wstring::npos) art.replace(at, 10, L"=w544-h544");
    // Só link https direto: o Discord busca a imagem por ele.
    return art.rfind(L"https://", 0) == 0 && art.size() <= 256 ? art : L"";
}

std::string Activity(const Song& song, ULONGLONG songAt) {
    using namespace std::chrono;
    const long long nowMs = duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
    // Onde a música está agora: a posição que a página deu, mais o que passou desde então.
    const long long elapsed = static_cast<long long>(GetTickCount64() - songAt);
    const long long start = nowMs - static_cast<long long>(song.position) * 1000 - elapsed;
    std::string json = "{\"type\":2,\"status_display_type\":1";
    json += ",\"details\":" + Quote(Fit(song.title));
    if (!song.artist.empty()) json += ",\"state\":" + Quote(Fit(song.artist));
    if (song.length > 0) json += ",\"timestamps\":{\"start\":" + std::to_string(start) + ",\"end\":" + std::to_string(start + static_cast<long long>(song.length) * 1000) + "}";
    const std::wstring art = BigArt(song.art);
    json += ",\"assets\":{";
    if (!art.empty()) json += "\"large_image\":" + Quote(Utf8(art)) + ",\"large_text\":" + Quote(Fit(song.title)) + ",";
    json += "\"small_text\":\"Ranga YTM\"}";
    if (song.link.rfind(L"https://", 0) == 0 && song.link.size() <= 512) {
        json += ",\"buttons\":[{\"label\":\"Ouvir no YouTube Music\",\"url\":" + Quote(Utf8(song.link)) + "}]";
    }
    return json + "}";
}

void Loop() {
    std::wstring shownKey;     // a música e se toca, do último status mandado
    long long shownStart = 0;  // o começo da música (relógio do Discord) do último status
    bool shown = false;
    ULONGLONG nextTry = 0;
    while (g_running) {
        WaitForSingleObject(g_wake, 2000);
        if (!g_running) break;
        if (!g_enabled) {
            if (g_pipe != INVALID_HANDLE_VALUE) {
                if (shown) SetActivity("null");
                Close();
            }
            shown = false;
            continue;
        }
        Song song;
        ULONGLONG songAt = 0;
        bool has = false;
        {
            std::lock_guard<std::mutex> hold(g_lock);
            song = g_song;
            songAt = g_songAt;
            has = g_hasSong;
        }
        if (g_pipe == INVALID_HANDLE_VALUE) {
            shown = false;
            if (GetTickCount64() < nextTry) continue;
            if (!Connect()) {
                nextTry = GetTickCount64() + 15000; // Discord fechado: tenta de novo daqui a pouco
                continue;
            }
        } else {
            Drain(0); // o Discord fechou? (e o que ele mandou sem pedir)
            if (g_pipe == INVALID_HANDLE_VALUE) continue;
        }
        const bool want = has && song.playing;
        if (!want) {
            // Pausado (ou nada tocando): some do perfil, como no Spotify depois de pausar.
            if (shown && SetActivity("null")) shown = false;
            continue;
        }
        // Só manda quando muda o que o Discord mostra: outra música, voltou a tocar, ou pulou no tempo (o
        // Discord aceita poucas mudanças por minuto; o relógio ele mesmo anda).
        using namespace std::chrono;
        const long long nowMs = duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
        const long long start = nowMs - static_cast<long long>(song.position) * 1000 - static_cast<long long>(GetTickCount64() - songAt);
        const std::wstring key = song.title + L"\n" + song.artist + L"\n" + std::to_wstring(song.length);
        if (shown && key == shownKey && std::llabs(start - shownStart) < 4000) continue;
        if (SetActivity(Activity(song, songAt))) {
            shown = true;
            shownKey = key;
            shownStart = start;
        }
    }
    if (g_pipe != INVALID_HANDLE_VALUE) {
        if (shown) SetActivity("null");
        Close();
    }
}

}

void Start(const std::wstring& options) {
    g_options = options;
    g_enabled = GetPrivateProfileIntW(L"discord", L"ligado", 1, options.c_str()) != 0;
    g_wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    g_running = true;
    g_thread = std::thread(Loop);
}

void Stop() {
    if (!g_running) return;
    g_running = false;
    SetEvent(g_wake);
    if (g_thread.joinable()) g_thread.join();
    CloseHandle(g_wake);
}

bool Enabled() { return g_enabled; }

void SetEnabled(bool on) {
    g_enabled = on;
    WritePrivateProfileStringW(L"discord", L"ligado", on ? L"1" : L"0", g_options.c_str());
    if (g_wake != nullptr) SetEvent(g_wake);
}

void Update(const Song& song) {
    {
        std::lock_guard<std::mutex> hold(g_lock);
        g_song = song;
        g_songAt = GetTickCount64();
        g_hasSong = true;
    }
    if (g_wake != nullptr) SetEvent(g_wake);
}

}
