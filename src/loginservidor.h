// The server menu of the login screen, as in the official NuvioTV client
// (ui/screens/account/ServerConnectionDialogs.kt):
//
//   - a "⋮" button at the top left of the login (login.c draws the screen and owns its focus;
//     this module draws the button and everything it opens);
//   - its menu: "Usar o servidor oficial" (only while a custom server is active and the build has
//     an official one) and "Conectar a um servidor próprio" / "Conectar a outro servidor";
//   - "Conectar": the Backend URL field + Cancelar / Verificar servidor (/.well-known/nuvio
//     discovery on servidor.c's thread), then the review dialog with the trust warning
//     (public / private host, http / https) + Cancelar / Confio neste servidor;
//   - "Usar o servidor oficial?": Cancelar / Usar o servidor oficial.
//
// Switching wipes the account (servidor.h) and login.c restarts its flow on the new server.
#ifndef NV_LOGINSERVIDOR_H
#define NV_LOGINSERVIDOR_H
#include <SDL2/SDL.h>

#define LSRV_BOTAO_TAM 64.0f

void lsrv_iniciar(void);
// The "⋮" button. `k` = focus animation (0..1); `focar`/`indice` = login.c's touch callback.
void lsrv_botao_desenhar(float x, float y, float k, void (*focar)(int, int), int indice);
// Opens the menu under the button (OK on the button).
void lsrv_abrir(void);
// 1 while the menu or one of its dialogs is up: login.c then hands it the input.
int  lsrv_aberto(void);

// Events while open (login.c calls it before its own handling). 1 = consumed.
int  lsrv_evento(const SDL_Event *e);
// 1 while this module's keyboard field is open: login.c then hands it the result.
int  lsrv_campo_aberto(void);
void lsrv_teclado(int resultado);   // TECLADO_PRONTO / TECLADO_CANCELOU
// Once per frame. 1 on the frame the active server CHANGED (the account was already wiped):
// login.c then restarts its flow on the new server.
int  lsrv_atualizar(float dt);
// The menu and the dialogs, over the login (after it, before the keyboard).
void lsrv_desenhar(void);

#endif
