// Login screen: large code, address, and nothing else.
//
// It is the FIRST screen of the app when there is no account, and it covers everything.
// There is no text field: the busca.c keyboard only has "a-z0-9", with no capitals,
// no "@" and no dot, so the email and password cannot be typed here. The phone does
// the typing; the TV just shows the code and waits.
#ifndef NV_LOGIN_H
#define NV_LOGIN_H
#include <SDL2/SDL.h>

// Art folder (the background of the screen comes from art/marcas/login-fundo.jpg).
void login_recursos(const char *dirArte);
// Draws the striped background across the whole screen (loads on first use).
// 0 when the file does not exist; the caller draws its own background.
// Also used by the profile choice with the mural switched off.
int  login_fundo_desenhar(float alfa);
// Releases the background texture; called when the person moves past the login and
// the profile choice.
void login_soltar(void);
void login_iniciar(void);
void login_evento(const SDL_Event *e);
void login_atualizar(float dt, Uint32 agora);
void login_desenhar(Uint32 agora);

// 1 when the screen has finished its work (there is a session) and the app should move on.
int  login_concluido(void);   // signed in, or local-only mode chosen (sessao_dentro)
// The person chose "Usar sem conta" (sessao.h local-only mode): open the home, no account cycle.
int  login_local(void);

#endif
