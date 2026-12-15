#include "login.h"
#include "iconeapp.h"
#include "logoapp.h"
#include "sessao.h"
#include "nuvem.h"
#include "servidor.h"
#include "loginservidor.h"
#include "qrtex.h"
#include "gfx.h"
#include "text.h"
#include "anim.h"
#include "layout.h"
#include "teclado.h"
#include "ponteiro.h"
#include "ajustes.h"
#include "idioma.h"
#include <SDL2/SDL_image.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// The QR is the main path, and not by taste. MEASURED in the server's response: the code has 32 hexadecimal digits and the URL ~63 characters. Nobody
// transcribes that from the TV to the phone without error - without the QR, this screen does not work.
// 360, not the 440 it had: the button stack under the code gained "Usar sem conta" and the screen
// still has to end above the bottom margin. A 360 px code still reads from across the room.
#define LG_QR_LADO       360.0f
#define LG_BLOCO_W      lgBlocoW()
#define LG_PILL_W        360.0f
#define LG_PILL_H         76.0f
#define LG_EMAIL_PILL_W  560.0f
#define LG_CAMPO_W       760.0f
#define LG_CAMPO_H        88.0f
#define LG_MOSTRAR_W     150.0f
static float lgBlocoW(void) {
#ifdef NV_TOUCH_UI
  if (NV_TELA_H > NV_TELA_W) return NV_TELA_W - 2.0f * NV_MARGEM_X;
#endif
  return 1100.0f;
}

static float animBotao;
static float pulso;

// LOGIN BY E-MAIL AND PASSWORD (#216). The QR remains the TV's path; e-mail comes in as an option next to it, for whoever is on an Android phone/tablet
// (scanning one's own screen does not work) or has no other device. The fields open the keyboard modal (teclado.h), which on Android calls the system
// keyboard and on TV offers the grid, dictation and the phone.
enum { LG_QR = 0, LG_EMAIL };
enum { LE_EMAIL = 0, LE_SENHA, LE_MOSTRAR, LE_ENTRAR, LE_QR, LE_LOCAL, LE_N };
static int modo, foco, focoQr;
// The server menu button ("⋮", top left, loginservidor.h), as in the official NuvioTV client: UP
// from the first item of either screen reaches it, DOWN goes back. Separate from foco/focoQr so
// the two screens keep their own focus underneath.
static int menuFocado;
static float animMenu;
static int campoAberto = -1;
static char email[TECLADO_LONGO + 1], senha[TECLADO_LONGO + 1];
static char aviso[160];          // erro local ("preencha..."), traduzido no desenho
static float animFoco[LE_N], animFocoQr[3];
static int esperando;            // e-mail request sent, response not back yet
static int senhaVisivel;         // "Mostrar" na senha (campo e modal)

// The e-mail: lowercase (the server compares without case), digits and what an address uses. The password: every printable ASCII, with spaces - it is the
// password the person created on the site, not one the app picks.
static const char *ALFA_EMAIL = "abcdefghijklmnopqrstuvwxyz0123456789@._-+";
static const char *ALFA_SENHA =
  "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789"
  " .,_-@!#$%&*+=?/\\:;'\"()[]{}<>^~`|";

static void apagarTexto(char *p, size_t n) { volatile char *v = p; while (n--) *v++ = 0; }

// How many buttons the QR screen has now: "Tentar de novo" only exists on error.
static int qrTemRetry(void) {
  SesEstado st = sessao_estado();
  return st == SES_ERRO || st == SES_DESLOGADO;
}
// What the active server offers (servidor.h): the official one has both; a custom server says in
// its /.well-known/nuvio which ones it has.
static int temQr(void) { return nuvem_pronta() && servidor_tem_qr(); }
static int temEmail(void) { return nuvem_pronta() && servidor_tem_email(); }
// The QR screen's buttons, top to bottom: "Tentar de novo" (on error), "Entrar com e-mail e senha"
// (when the server has it), "Usar sem conta" (always: sessao.h local-only mode). A build without
// a server has only the last one.
static int qrRetry(void) { return nuvem_pronta() && qrTemRetry(); }
static int qrN(void) { return qrRetry() + (temEmail() ? 1 : 0) + 1; }
// Index of the "e-mail" button on the QR screen.
static int qrEmail(void) { return temEmail() ? qrRetry() : -1; }
static int qrLocal(void) { return qrN() - 1; }

static void abrirEmail(void) {
  modo = LG_EMAIL; foco = email[0] ? LE_SENHA : LE_EMAIL; aviso[0] = 0;
}
static void voltarQr(void) {
  if (!temQr()) return;   // a custom server that signs in by e-mail only has no QR screen
  modo = LG_QR; focoQr = 0; aviso[0] = 0;
  apagarTexto(senha, sizeof senha);
  if (!sessao_logada() && sessao_estado() != SES_AGUARDANDO &&
      sessao_estado() != SES_PEDINDO && sessao_estado() != SES_EMAIL)
    sessao_login_comecar();
}
static void abrirCampo(int c) {
  campoAberto = c;
  if (c == LE_EMAIL) {
    teclado_abrir_com("E-mail", "O e-mail da sua conta Nuvio.", 120, ALFA_EMAIL, email);
    teclado_tipo(TECLADO_TIPO_EMAIL);
  } else {
    // The password COMES BACK to the modal (in dots): getting one letter wrong at the end of a long password must not force retyping everything with the D-pad.
    teclado_abrir_com("Senha", "A senha da sua conta Nuvio. Ela não aparece na tela.", 128, ALFA_SENHA, senha);
    teclado_tipo(TECLADO_TIPO_SENHA);
    teclado_mascarar(!senhaVisivel);
  }
}
static void enviar(void) {
  if (sessao_estado() == SES_EMAIL) return;
  if (!email[0] || !senha[0]) {
    snprintf(aviso, sizeof aviso, "%s", "Preencha o e-mail e a senha.");
    foco = email[0] ? LE_SENHA : LE_EMAIL;
    return;
  }
  aviso[0] = 0;
  sessao_login_email(email, senha);
  esperando = sessao_estado() == SES_EMAIL;
  // The password leaves the screen's memory right away: if wrong, the person types it again.
  apagarTexto(senha, sizeof senha);
}
static void entrarLocal(void);
static void okEmail(void) {
  switch (foco) {
    case LE_EMAIL: case LE_SENHA: abrirCampo(foco); break;
    case LE_MOSTRAR: senhaVisivel = !senhaVisivel; break;
    case LE_ENTRAR: enviar(); break;
    case LE_LOCAL: entrarLocal(); break;
    default: voltarQr(); break;
  }
}

// Pointer and finger: the target sets the focus; the OK (of the pointer) does the rest.
static void ptFocoEmail(int i, int b) { (void)b; if (modo == LG_EMAIL) { foco = i; menuFocado = 0; } }
static void ptFocoQr(int i, int b) { (void)b; if (modo == LG_QR) { focoQr = i; menuFocado = 0; } }

static GLuint texQr;
static char   qrDe[512];

// BACKGROUND (1.7.2): the art of the stripes, the same family as the splash. The opening dissolves the logo over it (abertura_fundo_fica), so the login
// screen is born from the splash without a cut. 1280x720 enlarged: it is background, it needs no more.
// Loaded on the first drawing and released on entry (login_soltar).
static char   fundoCam[600];
static GLuint texFundo;
static int    tentouFundo;

void login_recursos(const char *dirArte) {
  snprintf(fundoCam, sizeof fundoCam, "%s/marcas/login-fundo.jpg", dirArte ? dirArte : ".");
}

static void carregarFundo(void) {
  SDL_Surface *s, *c;
  tentouFundo = 1;
  if (!fundoCam[0]) return;
  s = IMG_Load(fundoCam);
  if (!s) { printf("[login] sem o fundo (%s)\n", fundoCam); return; }
  c = SDL_ConvertSurfaceFormat(s, SDL_PIXELFORMAT_ABGR8888, 0);   // RGBA em bytes
  SDL_FreeSurface(s);
  if (!c) return;
  glGenTextures(1, &texFundo);
  glBindTexture(GL_TEXTURE_2D, texFundo);
  glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
  glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, c->w, c->h, 0, GL_RGBA, GL_UNSIGNED_BYTE, c->pixels);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
  gfx_tex_esquecer(0);   // o gfx guarda a ultima textura ligada
  SDL_FreeSurface(c);
}

int login_fundo_desenhar(float alfa) {
  if (!tentouFundo) carregarFundo();
  if (!texFundo) return 0;
  gfx_tex_aspect_atual = 0.0f;
  gfx_rect((GfxRect){ 0, 0, NV_TELA_W, NV_TELA_H }, texFundo, GFX_TEXTO,
           0, 0, 0, 0.0f, 1, 1, 1, alfa);
  return 1;
}

void login_soltar(void) {
  if (texFundo) { gfx_tex_esquecer(texFundo); glDeleteTextures(1, &texFundo); texFundo = 0; }
  tentouFundo = 0;
}   // content already drawn, so as not to redo it on every frame

// Uploads the symbol as a texture instead of drawing one rectangle per module: version 4 has 33x33 = 1089 modules, and a thousand draw calls per frame
// cost more than the whole screen.
static void gerarTexQr(const char *texto) {
  if (!texto || !texto[0]) return;
  if (!strcmp(qrDe, texto) && texQr) return;
  if (!qr_textura(&texQr, texto)) { printf("[login] stage=qr class=capacity\n"); return; }
  snprintf(qrDe, sizeof qrDe, "%s", texto);
}

void login_iniciar(void) {
  animBotao = 0.0f;
  pulso = 0.0f;
  modo = LG_QR; foco = LE_EMAIL; focoQr = 0; campoAberto = -1; aviso[0] = 0; esperando = 0;
  senhaVisivel = 0;
  apagarTexto(senha, sizeof senha);
  menuFocado = 0;   // a build without a server focuses "Usar sem conta", its only button
  animMenu = 0.0f;
  // THE SIGN-IN SCREEN ALWAYS STARTS ON THE OFFICIAL SERVER: a private server lives only while its
  // account is signed in. Getting here without one (app start, "Sair da conta", a session lost)
  // forgets it; whoever wants it again types the address in the ⋮ menu.
  if (servidor_proprio() && !sessao_logada()) servidor_esquecer();
  lsrv_iniciar();
  // The QR screen is the default, on the official server and on a custom one that offers it; a
  // server with only e-mail sign-in opens on the form.
  if (!temQr() && temEmail()) { abrirEmail(); return; }
  if (!nuvem_pronta()) return;
  // Requests the code RIGHT AWAY, without waiting for OK: the person who has just installed the app has nothing to decide on this screen, and an "entrar"
  // button before the code only adds a tap and a few seconds of waiting after it.
  if (!sessao_logada()) sessao_login_comecar();
}

// The server changed (loginservidor.c already wiped the previous account): the flow restarts on
// the new one, on the screen it supports.
static void servidorTrocado(void) {
  aviso[0] = 0; esperando = 0; menuFocado = 0;
  apagarTexto(senha, sizeof senha);
  modo = LG_QR; focoQr = 0;
  if (!nuvem_pronta()) return;
  if (!temQr() && temEmail()) { abrirEmail(); return; }
  if (temQr()) sessao_login_comecar();
}

// LOCAL-ONLY MODE: no account, no server. The login flow in progress stops (no QR poll left
// asking); app.c sees login_local() on the next frame and opens the home.
static void entrarLocal(void) {
  apagarTexto(senha, sizeof senha);
  servidor_esquecer();   // local-only mode uses no server; the next sign-in starts official
  sessao_entrar_local();
}

void login_evento(const SDL_Event *e) {
  SDL_Keycode k;
  int ok, voltar;
  if (teclado_aberto()) { teclado_evento(e); return; }
  if (lsrv_evento(e)) return;
  if (e->type != SDL_KEYDOWN) return;
  k = e->key.keysym.sym;
  ok = (k == SDLK_RETURN || k == SDLK_KP_ENTER || k == SDLK_SPACE) && !e->key.repeat;
  voltar = k == SDLK_AC_BACK || k == SDLK_ESCAPE || e->key.keysym.scancode == NV_SCANCODE_BACK;
  if (menuFocado) {
    if (ok) { lsrv_abrir(); return; }
    if (k == SDLK_DOWN) { menuFocado = 0; return; }
    if (!voltar) return;
  }
  if (modo == LG_EMAIL) {
    if (voltar) { voltarQr(); return; }
    if (sessao_estado() == SES_EMAIL) return;   // esperando o servidor
    // Show sits to the right of the password: up/down skip it.
    if (k == SDLK_UP && foco == LE_EMAIL) menuFocado = 1;
    else if (k == SDLK_UP)
      foco = foco == LE_LOCAL ? (temQr() ? LE_QR : LE_ENTRAR) :
             foco == LE_QR ? LE_ENTRAR : foco == LE_ENTRAR ? LE_SENHA : LE_EMAIL;
    else if (k == SDLK_DOWN)
      foco = foco == LE_EMAIL ? LE_SENHA :
             foco == LE_ENTRAR ? (temQr() ? LE_QR : LE_LOCAL) :
             foco == LE_QR || foco == LE_LOCAL ? LE_LOCAL : LE_ENTRAR;
    else if (k == SDLK_RIGHT && foco == LE_SENHA) foco = LE_MOSTRAR;
    else if (k == SDLK_LEFT && foco == LE_MOSTRAR) foco = LE_SENHA;
    else if (ok) okEmail();
    return;
  }
  if (k == SDLK_UP && focoQr > 0) focoQr--;
  else if (k == SDLK_UP) menuFocado = 1;
  else if (k == SDLK_DOWN && focoQr + 1 < qrN()) focoQr++;
  else if (ok && qrN()) {
    if (focoQr >= qrN()) focoQr = qrN() - 1;
    if (focoQr == qrLocal()) { entrarLocal(); return; }
    if (focoQr == qrEmail()) { abrirEmail(); return; }
    // "Tentar de novo". OK only makes sense when there is something to redo. With the code on screen the only button is the e-mail one: restarting the flow would
    // replace the code the person has just typed on the phone.
    if (sessao_estado() == SES_ERRO || sessao_estado() == SES_DESLOGADO)
      sessao_login_comecar();
  }
}

void login_atualizar(float dt, Uint32 agora) {
  int i, r;
  sessao_passo((unsigned)agora);
  animBotao = anim_mola(animBotao, 1.0f, dt, NV_MOLA_FOCO);
  pulso += dt;
  teclado_atualizar(dt, agora);
  if (lsrv_atualizar(dt)) servidorTrocado();
  // The menu's URL field takes the keyboard result before the e-mail form does.
  if (lsrv_campo_aberto()) {
    r = teclado_resultado();
    if (r != TECLADO_NADA) lsrv_teclado(r);
    r = TECLADO_NADA;
  } else r = teclado_resultado();
  if (r != TECLADO_NADA && campoAberto >= 0) {
    int seguir = 0;
    if (campoAberto == LE_SENHA) senhaVisivel = !teclado_mascarado();
    if (r == TECLADO_PRONTO) {
      // DONE/ENTER ADVANCES (#216): from e-mail straight to password, from password to Entrar. With the remote alone, that is two OKs fewer.
      if (campoAberto == LE_EMAIL) {
        snprintf(email, sizeof email, "%s", teclado_texto());
        foco = LE_SENHA;
        seguir = 1;
      } else {
        snprintf(senha, sizeof senha, "%s", teclado_texto());
        foco = LE_ENTRAR;
      }
      aviso[0] = 0;
    }
    teclado_esquecer();
    campoAberto = -1;
    if (seguir) abrirCampo(LE_SENHA);
  }
  // Failed: the focus goes to where the person fixes it.
  // (The state changes on the request's thread, between frames: hence the flag.)
  if (esperando && sessao_estado() != SES_EMAIL) {
    esperando = 0;
    if (modo == LG_EMAIL && !sessao_logada()) foco = LE_SENHA;
  }
  if (focoQr >= qrN() && qrN()) focoQr = qrN() - 1;
  { int livre = !teclado_aberto() && !lsrv_aberto() && !menuFocado;
    for (i = 0; i < LE_N; i++)
      animFoco[i] = anim_mola(animFoco[i], modo == LG_EMAIL && foco == i && livre ? 1.0f : 0.0f,
                              dt, NV_MOLA_FOCO);
    for (i = 0; i < 3; i++)
      animFocoQr[i] = anim_mola(animFocoQr[i], modo == LG_QR && focoQr == i && livre ? 1.0f : 0.0f,
                                dt, NV_MOLA_FOCO); }
  animMenu = anim_mola(animMenu, menuFocado && !lsrv_aberto() && !teclado_aberto() ? 1.0f : 0.0f,
                       dt, NV_MOLA_FOCO);
}

// Pilula de botao: cheia e clara no foco, vidro discreto fora dele.
static void pilula(float cx, float y, float w, const char *rot, float k, float alpha,
                   PonteiroFn focar, int i) {
  GfxRect pill = { cx - w * 0.5f, y, w, LG_PILL_H };
  TxtLinha t;
  int tom = k >= 0.5f ? 24 : 236;
  gfx_cor(pill, NV_RAIO_PILL, 1.0f, 1.0f, 1.0f, anim_mistura(0.12f, 0.92f, k) * alpha);
  t = txt_linha_corta(TXT_BODY, rot, tom, tom, tom + 2 > 255 ? 255 : tom + 2, 255, w - 48.0f);
  txt_desenhar_alpha(t, cx - t.w * 0.5f, y + (LG_PILL_H - t.h) * 0.5f, alpha);
  if (focar) ponteiro_alvo(pill.x, pill.y, pill.w, pill.h, focar, NULL, i, 0);
}

static void linhaCentrada(TxtEstilo est, const char *s, int r, int g, int b,
                          float y, float alpha) {
  TxtLinha l = txt_linha_corta(est, s, r, g, b, 255, LG_BLOCO_W);
  txt_desenhar_alpha(l, (NV_TELA_W - l.w) * 0.5f, y, alpha);
}
static float tituloLogin(float y) {
#ifdef NV_TOUCH_UI
  const char *s = i18n("Entrar na sua conta");
  if (NV_TELA_H > NV_TELA_W && txt_largura(TXT_TITULO1, s) > LG_BLOCO_W)
    return txt_bloco_corta(TXT_TITULO1, s, 255, 255, 255,
                          (NV_TELA_W - LG_BLOCO_W) * 0.5f, y, LG_BLOCO_W,
                          86.0f, 1.0f, 2) + 42.0f;
#endif
  linhaCentrada(TXT_TITULO1, "Entrar na sua conta", 255, 255, 255, y, 1.0f);
  return 118.0f;
}

// Field on the e-mail screen: label on top, box with the value (or dots).
static void campo(float y, int i, const char *rotulo, const char *valor, int oculto) {
  float x = (NV_TELA_W - LG_CAMPO_W) * 0.5f, k = animFoco[i];
  GfxRect cx = { x, y + 42.0f, LG_CAMPO_W, LG_CAMPO_H };
  float ar, ag, ab;
  TxtLinha r = txt_linha(TXT_CAPTION, rotulo, 176, 178, 186, 255);
  txt_desenhar_alpha(r, x + 4.0f, y, 1.0f);
  ajustes_acento(&ar, &ag, &ab);
  gfx_cor(cx, NV_RAIO_CARD, 1.0f, 1.0f, 1.0f, anim_mistura(0.07f, 0.13f, k));
  if (k > 0.01f)
    gfx_vidro_aro((GfxRect){ cx.x - 6, cx.y - 6, cx.w + 12, cx.h + 12 }, NV_RAIO_CARD, 2.5f,
                  ar, ag, ab, 0.95f * k);
  ponteiro_alvo(cx.x, y, cx.w, cx.h + 42.0f, ptFocoEmail, NULL, i, 0);
  if (valor[0]) {
    char pontos[TECLADO_LONGO * 3 + 1];
    TxtLinha t;
    float larg = cx.w - 48.0f - (i == LE_SENHA ? LG_MOSTRAR_W + 12.0f : 0.0f);
    if (oculto) {
      size_t j, n = strlen(valor);
      for (j = 0; j < n && j < TECLADO_LONGO; j++) memcpy(pontos + j * 3, "\xE2\x80\xA2", 3);
      pontos[j * 3] = 0;
    }
    // The value is the person's; txt_linha looks for a translation, and an e-mail never matches.
    t = txt_linha(TXT_HEADLINE, oculto ? pontos : valor, 240, 242, 248, 255);
    gfx_recorte(cx.x + 24.0f, cx.y, larg, cx.h);
    txt_desenhar_alpha(t, cx.x + 24.0f - (t.w > larg ? t.w - larg : 0.0f),
                       cx.y + (cx.h - t.h) * 0.5f, 1.0f);
    gfx_sem_recorte();
  }
}

static void desenharEmail(float y, Uint32 agora) {
  SesEstado st = sessao_estado();
  const char *falha = sessao_erro_email();
  (void)agora;
  linhaCentrada(TXT_BODY, "Use o e-mail e a senha da sua conta Nuvio.", 176, 178, 186, y, 1.0f);
  y += 84.0f;
  campo(y, LE_EMAIL, "E-mail", email, 0);
  y += 42.0f + LG_CAMPO_H + 30.0f;
  campo(y, LE_SENHA, "Senha", senha, !senhaVisivel);
  // SHOW/HIDE inside the field, on the right (as on websites).
  { float x = (NV_TELA_W + LG_CAMPO_W) * 0.5f - LG_MOSTRAR_W - 12.0f;
    float yb = y + 42.0f + (LG_CAMPO_H - 60.0f) * 0.5f, k = animFoco[LE_MOSTRAR];
    GfxRect b = { x, yb, LG_MOSTRAR_W, 60.0f };
    int tom = k >= 0.5f ? 24 : 220;
    TxtLinha t = txt_linha(TXT_CAPTION, senhaVisivel ? "Ocultar" : "Mostrar", tom, tom, tom, 255);
    gfx_cor(b, NV_RAIO_PILL, 1.0f, 1.0f, 1.0f, anim_mistura(0.10f, 0.92f, k));
    txt_desenhar_alpha(t, b.x + (b.w - t.w) * 0.5f, b.y + (b.h - t.h) * 0.5f, 1.0f);
    ponteiro_alvo(b.x, b.y, b.w, b.h, ptFocoEmail, NULL, LE_MOSTRAR, 0); }
  y += 42.0f + LG_CAMPO_H + 48.0f;
  pilula(NV_TELA_W * 0.5f, y, LG_EMAIL_PILL_W, st == SES_EMAIL ? "Entrando…" : "Entrar",
         animFoco[LE_ENTRAR], 1.0f, ptFocoEmail, LE_ENTRAR);
  y += LG_PILL_H + 24.0f;
  if (temQr()) {
    pilula(NV_TELA_W * 0.5f, y, LG_EMAIL_PILL_W, "Usar o código QR",
           animFoco[LE_QR], 1.0f, ptFocoEmail, LE_QR);
    y += LG_PILL_H + 24.0f;
  }
  pilula(NV_TELA_W * 0.5f, y, LG_EMAIL_PILL_W, "Usar sem conta",
         animFoco[LE_LOCAL], 1.0f, ptFocoEmail, LE_LOCAL);
  y += LG_PILL_H + 36.0f;
  if (aviso[0]) linhaCentrada(TXT_BODY, aviso, 236, 108, 108, y, 1.0f);
  else if (st != SES_EMAIL && falha[0]) {
    // Already comes translated from sessao.c (i18n format): it does not pass through again.
    TxtLinha l = txt_linha_corta(TXT_BODY, falha, 236, 108, 108, 255, LG_BLOCO_W);
    txt_desenhar_alpha(l, (NV_TELA_W - l.w) * 0.5f, y, 1.0f);
  }
}

static void ptMenu(int i, int b) { (void)i; (void)b; if (!lsrv_aberto()) menuFocado = 1; }

// What goes over the screen: the server menu and its dialogs, then the keyboard (which the menu's
// URL field opens too).
static void desenharCamadas(Uint32 agora) {
  lsrv_desenhar();
  teclado_desenhar(agora);
}

// The QR screen's stack: "Entrar com e-mail e senha" (only when the server has e-mail sign-in),
// then "Usar sem conta" right under it.
static void botoesQr(float y, float alpha) {
  if (temEmail()) {
    pilula(NV_TELA_W * 0.5f, y, LG_EMAIL_PILL_W, "Entrar com e-mail e senha",
           animFocoQr[qrEmail()], alpha, ptFocoQr, qrEmail());
    y += LG_PILL_H + 24.0f;
  }
  pilula(NV_TELA_W * 0.5f, y, LG_EMAIL_PILL_W, "Usar sem conta", animFocoQr[qrLocal()], alpha, ptFocoQr, qrLocal());
}

void login_desenhar(Uint32 agora) {
  SesEstado st = sessao_estado();
  float y;
  (void)agora;

  { GfxRect tela = { 0, 0, NV_TELA_W, NV_TELA_H };
    if (!login_fundo_desenhar(1.0f))
      gfx_cor(tela, 0.0f, NV_COR_FUNDO_R, NV_COR_FUNDO_G, NV_COR_FUNDO_B, 1.0f); }
  // The whole screen is the layer: nothing behind it receives touch.
  ponteiro_camada();
  ponteiro_alvo(0, 0, NV_TELA_W, NV_TELA_H, NULL, NULL, 0, 0);

  // The server menu at the top left, as NuvioTV; the logo moves to its right.
  lsrv_botao_desenhar(NV_MARGEM_X, NV_MARGEM_Y + (72.0f - LSRV_BOTAO_TAM) * 0.5f, animMenu, ptMenu, 0);
  logoapp_marca((GfxRect){ NV_MARGEM_X + LSRV_BOTAO_TAM + 20.0f, NV_MARGEM_Y, 72.0f, 72.0f }, 1.0f);

  y = 118.0f;
  y += tituloLogin(y);

  if (modo == LG_EMAIL && nuvem_pronta()) {
    desenharEmail(y, agora);
    desenharCamadas(agora);
    return;
  }

  if (!nuvem_pronta()) {
    // This case is a BUILD problem, not the user's: the package went out without the server configuration. Saying "erro ao entrar" would send the person to try
    // again forever against something that will never work.
    linhaCentrada(TXT_HEADLINE, "Este pacote foi montado sem servidor.",
                  236, 108, 108, y, 1.0f);
    linhaCentrada(TXT_BODY,
                  "Use o app sem conta, ou conecte um servidor próprio pelo menu.",
                  176, 178, 186, y + 62.0f, 1.0f);
    botoesQr(y + 160.0f, 1.0f);
    desenharCamadas(agora);
    return;
  }

  switch (st) {
    case SES_PEDINDO:
      linhaCentrada(TXT_HEADLINE, "Preparando o código…", 210, 212, 220, y, 1.0f);
      botoesQr(y + 110.0f, 1.0f);
      break;

    case SES_AGUARDANDO: {
      const char *url = sessao_url_login();
      linhaCentrada(TXT_BODY, "Aponte a câmera do celular para o código:",
                    176, 178, 186, y, 1.0f);
      y += 62.0f;

      gerarTexQr(url);
      if (texQr) {
        // A light frame a little larger than the symbol: on the dark background of the screen, the texture's quiet zone alone would be enough, but the rounded frame makes
        // the block read as a card and not as a white hole in the middle of the screen.
        GfxRect moldura = { (NV_TELA_W - LG_QR_LADO - 32.0f) * 0.5f, y - 16.0f,
                            LG_QR_LADO + 32.0f, LG_QR_LADO + 32.0f };
        GfxRect r = { (NV_TELA_W - LG_QR_LADO) * 0.5f, y, LG_QR_LADO, LG_QR_LADO };
        gfx_cor(moldura, 0.06f, 1.0f, 1.0f, 1.0f, 1.0f);
        gfx_tex_aspect_atual = 0.0f;   // 1:1, sem recorte
        gfx_rect(r, texQr, GFX_SNAP, 0, 0.0f, 0.0f, 0.0f, 0, 0, 0, 1.0f);
      } else {
        linhaCentrada(TXT_HEADLINE, "não consegui desenhar o código",
                      236, 108, 108, y + 100.0f, 1.0f);
      }
      y += LG_QR_LADO + 42.0f;

      // The address in text is the emergency exit for whoever has no camera - it is not the main path, and that is why it comes in small type.
      if (url[0]) linhaCentrada(TXT_CAPTION, url, 150, 152, 160, y, 1.0f);
      y += 46.0f;

      // Sign of life. Without it the screen stays still for minutes and looks frozen - and the person restarts the app in the middle of the login. Slow breathing
      // (2 s cycle), not blinking: blinking in waiting text reads as an alert.
      { float a = 0.5f + 0.5f * sinf(pulso * 3.14159f);
        linhaCentrada(TXT_CAPTION, "Aguardando a autorização…",
                      150, 152, 160, y, 0.45f + 0.40f * a); }
      y += 64.0f;
      botoesQr(y, 1.0f);
      break;
    }

    case SES_TROCANDO:
      linhaCentrada(TXT_HEADLINE, "Autorizado. Entrando…", 210, 212, 220, y, 1.0f);
      break;

    case SES_LOGADO:
      linhaCentrada(TXT_HEADLINE, "Pronto.", 210, 212, 220, y, 1.0f);
      break;

    case SES_ERRO:
    case SES_DESLOGADO:
    default: {
      const char *msg = sessao_erro();
      linhaCentrada(TXT_HEADLINE, msg[0] ? msg : "Não consegui falar com o servidor.",
                    236, 108, 108, y, 1.0f);
      y += 96.0f;
      pilula(NV_TELA_W * 0.5f, y, LG_EMAIL_PILL_W, "Tentar de novo",
             animFocoQr[0], animBotao, ptFocoQr, 0);
      botoesQr(y + LG_PILL_H + 24.0f, animBotao);
      break;
    }
  }
  desenharCamadas(agora);
}

int login_concluido(void) { return sessao_dentro(); }
int login_local(void) { return sessao_local(); }
