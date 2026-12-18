#pragma once

// O que está tocando no perfil do Discord ("Ouvindo Ranga YTM", com a música, o artista, a capa e o tempo), como o
// Spotify faz. É o Rich Presence: o Discord de PC aberto escuta num cano local do Windows (\\.\pipe\discord-ipc-0);
// nada vai pela internet daqui. Sem o Discord aberto, o app segue igual e tenta de novo de tempos em tempos.
// Liga e desliga pela bandeja (opcoes.ini [discord] ligado).

#include <string>

namespace Discord {

struct Song {
    std::wstring title, artist, art, link; // link: a música no site, para o botão (pode ser vazio)
    bool playing = false;
    int position = 0, length = 0; // segundos
};

void Start(const std::wstring& options);
void Stop();

bool Enabled();
void SetEnabled(bool on);

// O estado novo da página (chamado a cada mudança; o Discord só recebe quando algo que ele mostra mudou).
void Update(const Song& song);

}
