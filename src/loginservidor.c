#include "loginservidor.h"
#include "servidor.h"
#include "sessao.h"
#include "nuvem.h"
#include "teclado.h"
#include "gfx.h"
#include "text.h"
#include "anim.h"
#include "layout.h"
#include "ponteiro.h"
#include "ajustes.h"
#include "idioma.h"
#include <stdio.h>
#include <string.h>
#include <ctype.h>

// What is up: nothing, the menu under the button, or one of the three dialogs.
enum { TELA_NADA = 0, TELA_MENU, TELA_CONECTAR, TELA_REVISAR, TELA_OFICIAL };
// Menu items (OFICIAL only while a custom server is active and the build has an official one).
enum { IT_OFICIAL = 0, IT_CONECTAR, IT_N };
// Dialog focus: the URL field (CONECTAR only) and the two buttons, Cancelar left, the action right.
enum { F_CAMPO = 0, F_CANCELAR, F_ACAO, F_N };

#define MENU_W        480.0f
#define MENU_ITEM_H    68.0f
#define DLG_W         860.0f
#define DLG_W_REVISAR 1000.0f
#define DLG_PAD        44.0f
#define BOTAO_H        76.0f
#define CAMPO_H        88.0f

// What a URL uses (the system keyboard on Android, the grid on TV).
static const char *ALFA_URL = "abcdefghijklmnopqrstuvwxyz0123456789.:/-_~%+";

static int  tela, foco, focoMenu, campo;
static int  buscando;          // discovery in flight (servidor.c thread)
static int  pendente;          // 1 = custom server chosen, 2 = back to official; waits for the login thread
static char url[TECLADO_LONGO + 1];
static char erro[SRV_ERRO_MAX];
static char achadoHub[SRV_URL_MAX];
static ServidorDesc achado;    // the discovery result shown on the review dialog
static float animAbre, animFoco[F_N], animMenu[IT_N];

static int temOficial(void) { return servidor_proprio() && nuvem_padrao_pronto(); }
static int primeiroItem(void) { return temOficial() ? IT_OFICIAL : IT_CONECTAR; }
static int urlVazia(void) {
  const char *p = url;
  while (*p && isspace((unsigned char)*p)) p++;
  return !*p;
}
static int podeVerificar(void) { return !urlVazia() && !buscando; }

static void esquecerAchado(void) {
  memset(&achado, 0, sizeof achado);
  achadoHub[0] = 0;
}

static void fechar(void) {
  if (pendente) return;                 // switching: the dialog stays until it finishes (NuvioTV)
  tela = TELA_NADA;
  if (buscando) { servidor_descoberta_cancelar(); buscando = 0; }
  // (The URL keyboard cannot be open here: while it is, login.c hands every key to it.)
  esquecerAchado();
  erro[0] = 0;
}

void lsrv_iniciar(void) {
  tela = TELA_NADA; campo = 0; animAbre = 0.0f;
  memset(animFoco, 0, sizeof animFoco);
  memset(animMenu, 0, sizeof animMenu);
  // A discovery or a pending switch from a previous visit is not resumed: the person is not
  // looking at it any more.
  if (buscando) { servidor_descoberta_cancelar(); buscando = 0; }
  pendente = 0;
  esquecerAchado();
  erro[0] = 0;
}

void lsrv_abrir(void) {
  tela = TELA_MENU;
  focoMenu = primeiroItem();
}
int lsrv_aberto(void) { return tela != TELA_NADA; }
int lsrv_campo_aberto(void) { return campo; }

static void abrirConectar(void) {
  tela = TELA_CONECTAR;
  foco = F_CAMPO;
  erro[0] = 0;
  esquecerAchado();
  // Always empty: no server is suggested, whoever connects one types it.
  url[0] = 0;
}

static void abrirCampo(void) {
  campo = 1;
  teclado_abrir_com("Conectar a um servidor próprio",
                    "Digite o endereço do backend informado pelo administrador do seu servidor.",
                    TECLADO_LONGO, ALFA_URL, url[0] ? url : NULL);
  teclado_tipo(TECLADO_TIPO_URL);
}

void lsrv_teclado(int r) {
  campo = 0;
  if (r == TECLADO_PRONTO) {
    snprintf(url, sizeof url, "%s", teclado_texto());
    erro[0] = 0;
    // The next thing to do is to check it.
    foco = podeVerificar() ? F_ACAO : F_CAMPO;
  }
  teclado_esquecer();
}

static void verificar(void) {
  char e[SRV_ERRO_MAX] = "";
  if (!podeVerificar()) return;
  erro[0] = 0;
  if (servidor_descobrir(url, e, sizeof e)) buscando = 1;
  else snprintf(erro, sizeof erro, "%s", e);
}

static void acionar(void) {
  if (tela == TELA_MENU) {
    if (focoMenu == IT_OFICIAL) { tela = TELA_OFICIAL; foco = F_CANCELAR; erro[0] = 0; }
    else abrirConectar();
    return;
  }
  if (foco == F_CANCELAR) { fechar(); return; }
  if (tela == TELA_CONECTAR) {
    if (foco == F_CAMPO) { if (!buscando) abrirCampo(); }
    else verificar();
  } else if (tela == TELA_REVISAR) {
    erro[0] = 0;
    pendente = 1;
  } else if (tela == TELA_OFICIAL) {
    erro[0] = 0;
    pendente = 2;
  }
}

int lsrv_evento(const SDL_Event *e) {
  SDL_Keycode k;
  int ok, voltar;
  if (!tela) return 0;
  if (e->type != SDL_KEYDOWN) return 1;
  k = e->key.keysym.sym;
  ok = (k == SDLK_RETURN || k == SDLK_KP_ENTER || k == SDLK_SPACE) && !e->key.repeat;
  voltar = k == SDLK_AC_BACK || k == SDLK_ESCAPE || e->key.keysym.scancode == NV_SCANCODE_BACK;
  if (voltar) { fechar(); return 1; }
  if (pendente) return 1;                            // switching: nothing else to do
  if (tela == TELA_MENU) {
    if (k == SDLK_UP && focoMenu > primeiroItem()) focoMenu--;
    else if (k == SDLK_DOWN && focoMenu + 1 < IT_N) focoMenu++;
    else if (ok) acionar();
    return 1;
  }
  if (tela == TELA_CONECTAR && foco == F_CAMPO) {
    if (k == SDLK_DOWN) foco = podeVerificar() ? F_ACAO : F_CANCELAR;
    else if (ok) acionar();
    return 1;
  }
  if (k == SDLK_UP && tela == TELA_CONECTAR) foco = F_CAMPO;
  else if (k == SDLK_LEFT) foco = F_CANCELAR;
  else if (k == SDLK_RIGHT && (tela != TELA_CONECTAR || podeVerificar())) foco = F_ACAO;
  else if (ok) acionar();
  return 1;
}

static void ptMenu(int i, int b) { (void)b; if (tela == TELA_MENU) focoMenu = i; }
static void ptDialogo(int i, int b) {
  (void)b;
  if (pendente || tela < TELA_CONECTAR) return;
  if (i == F_CAMPO && tela != TELA_CONECTAR) return;
  if (i == F_ACAO && tela == TELA_CONECTAR && !podeVerificar()) return;
  foco = i;
}

int lsrv_atualizar(float dt) {
  int i;
  animAbre = anim_mola(animAbre, tela >= TELA_CONECTAR ? 1.0f : 0.0f, dt, NV_MOLA_FOCO);
  for (i = 0; i < F_N; i++)
    animFoco[i] = anim_mola(animFoco[i], tela >= TELA_CONECTAR && foco == i && !teclado_aberto() ? 1.0f : 0.0f,
                            dt, NV_MOLA_FOCO);
  for (i = 0; i < IT_N; i++)
    animMenu[i] = anim_mola(animMenu[i], tela == TELA_MENU && focoMenu == i ? 1.0f : 0.0f, dt, NV_MOLA_FOCO);

  if (buscando && servidor_descoberta_estado() != SRV_DESC_BUSCANDO) {
    char e[SRV_ERRO_MAX] = "";
    buscando = 0;
    if (servidor_descoberta_pegar(achadoHub, sizeof achadoHub, &achado, e, sizeof e)) {
      tela = TELA_REVISAR;
      foco = F_CANCELAR;                 // NuvioTV focuses Cancel on the trust dialog
    } else if (e[0]) {
      snprintf(erro, sizeof erro, "%s", e);
    }
  }

  // The switch happens only with no login request in flight: sessao_cancelar stops the QR poll
  // from being rescheduled, and a request already out finishes first (sessao_passo clears it).
  if (pendente) {
    char e[SRV_ERRO_MAX] = "";
    int ok;
    sessao_cancelar();
    if (sessao_ocupada()) return 0;
    if (pendente == 2) { servidor_aplicar_nuvem(); ok = 1; }
    else ok = servidor_aplicar_proprio(achadoHub, &achado, e, sizeof e);
    pendente = 0;
    if (!ok) { snprintf(erro, sizeof erro, "%s", e); return 0; }
    fechar();
    return 1;
  }
  return 0;
}

// ---------------------------------------------------------------- drawing

void lsrv_botao_desenhar(float x, float y, float k, void (*focar)(int, int), int indice) {
  float t = LSRV_BOTAO_TAM, cx = x + t * 0.5f, cy = y + t * 0.5f, d = 9.0f, i;
  float tom = k >= 0.5f ? 0.09f : 0.86f;
  // Transparent until focused, like NuvioTV's IconButton; the focused one is the app's bright pill.
  gfx_cor((GfxRect){ x, y, t, t }, NV_RAIO_PILL, 1.0f, 1.0f, 1.0f, anim_mistura(0.0f, 0.92f, k));
  for (i = -1.0f; i <= 1.0f; i += 1.0f)
    gfx_cor((GfxRect){ cx - d * 0.5f, cy + i * 13.0f - d * 0.5f, d, d }, NV_RAIO_PILL, tom, tom, tom + 0.01f, 1.0f);
  if (focar) ponteiro_alvo(x, y, t, t, focar, NULL, indice, 0);
}

static void pilulaFoco(GfxRect r, const char *rot, float k, int ativo, PonteiroFn focar, int i) {
  TxtLinha t;
  int tom = k >= 0.5f ? 24 : 236;
  float a = ativo ? 1.0f : 0.4f;
  gfx_cor(r, NV_RAIO_PILL, 1.0f, 1.0f, 1.0f, anim_mistura(0.12f, 0.92f, k) * a);
  t = txt_linha_corta(TXT_BODY, rot, tom, tom, tom + 2 > 255 ? 255 : tom + 2, 255, r.w - 40.0f);
  txt_desenhar_alpha(t, r.x + (r.w - t.w) * 0.5f, r.y + (r.h - t.h) * 0.5f, a);
  if (focar) ponteiro_alvo(r.x, r.y, r.w, r.h, focar, NULL, i, 0);
}

static void desenharMenu(void) {
  float x = NV_MARGEM_X, y = NV_MARGEM_Y + LSRV_BOTAO_TAM + 12.0f;
  int n = IT_N - primeiroItem(), i;
  float h = 12.0f + (float)n * (MENU_ITEM_H + 6.0f) + 6.0f;
  GfxRect card = { x, y, MENU_W, h };
  // Click outside closes it, as a dropdown does.
  ponteiro_camada();
  ponteiro_alvo(0, 0, NV_TELA_W, NV_TELA_H, NULL, NULL, 0, 0);
  gfx_cor_painel(card, NV_RAIO_CARD, 0.09f, 0.10f, 0.13f, 0.98f);
  gfx_vidro_aro(card, NV_RAIO_CARD, 1.0f, 1.0f, 1.0f, 1.0f, 0.10f);
  y += 12.0f;
  for (i = primeiroItem(); i < IT_N; i++) {
    GfxRect r = { x + 8.0f, y, MENU_W - 16.0f, MENU_ITEM_H };
    float k = animMenu[i];
    int tom = k >= 0.5f ? 24 : 236;
    const char *rot = i == IT_OFICIAL ? "Usar o servidor oficial" :
                      servidor_proprio() ? "Conectar a outro servidor" : "Conectar a um servidor próprio";
    TxtLinha t;
    gfx_cor(r, NV_RAIO_PILL, 1.0f, 1.0f, 1.0f, anim_mistura(0.0f, 0.92f, k));
    t = txt_linha_corta(TXT_BODY, rot, tom, tom, tom, 255, r.w - 40.0f);
    txt_desenhar_alpha(t, r.x + 20.0f, r.y + (r.h - t.h) * 0.5f, 1.0f);
    ponteiro_alvo(r.x, r.y, r.w, r.h, ptMenu, NULL, i, 0);
    y += MENU_ITEM_H + 6.0f;
  }
}

// Red box with the last error, as ServerMessage.
static float caixaErro(float x, float y, float w, int medir) {
  float h;
  if (!erro[0]) return 0.0f;
  h = txt_bloco_corta(TXT_CAPTION, erro, 255, 138, 128, x + 20.0f, y + 12.0f, w - 40.0f, 34.0f, 0.0f, 3) + 24.0f;
  if (!medir) {
    gfx_cor((GfxRect){ x, y, w, h }, NV_RAIO_CARD, 0.78f, 0.16f, 0.16f, 0.20f);
    txt_bloco_corta(TXT_CAPTION, erro, 255, 138, 128, x + 20.0f, y + 12.0f, w - 40.0f, 34.0f, 1.0f, 3);
  }
  return h + 20.0f;
}

// "Backend encontrado" / "Configuração do cliente": dot, label and value.
static float linhaDetalhe(float x, float y, float w, float cr, float cg, float cb,
                          const char *rotulo, const char *valor, int traduzir, int medir) {
  TxtLinha l, v;
  if (medir) return 84.0f;
  gfx_cor((GfxRect){ x, y + 14.0f, 20.0f, 20.0f }, NV_RAIO_PILL, cr, cg, cb, 1.0f);
  l = txt_linha_corta(TXT_CAPTION, rotulo, 150, 152, 162, 255, w - 48.0f);
  txt_desenhar_alpha(l, x + 40.0f, y, 1.0f);
  // The backend URL is the server's, not a sentence: it must not go through the translation.
  v = traduzir ? txt_linha_corta(TXT_BODY, valor, 240, 242, 248, 255, w - 48.0f)
               : txt_linha_corta_familia(TXT_BODY, valor, 240, 242, 248, 255, w - 48.0f, txt_fonte_interface());
  txt_desenhar_alpha(v, x + 40.0f, y + l.h + 6.0f, 1.0f);
  return 84.0f;
}

// The orange trust warning (ServerWarning): which risk, then what the operator can see.
static float avisoConfianca(float x, float y, float w, int medir) {
  const char *qual;
  float h = 20.0f, a = medir ? 0.0f : 1.0f, yy;
  int seguro = servidor_url_segura(achado.backend), publico = servidor_host_publico(achado.backend);
  if (!seguro && publico)
    qual = "Este servidor usa um endereço público e HTTP sem criptografia. Credenciais e dados sincronizados podem ser expostos no caminho.";
  else if (!seguro)
    qual = "Este servidor está numa rede privada, mas o tráfego HTTP não é criptografado. Outros aparelhos da rede podem conseguir lê-lo.";
  else if (publico)
    qual = "Este servidor usa um endereço público. O app não consegue verificar quem é o dono ou quem o opera.";
  else
    qual = "Este parece ser um servidor de rede privada, mas o app ainda não consegue verificar quem o controla.";
  yy = y + 20.0f;
  { TxtLinha t = txt_linha_corta(TXT_HEADLINE, "Conecte-se apenas a um servidor de confiança", 255, 204, 128, 255, w - 40.0f);
    if (!medir) txt_desenhar_alpha(t, x + 20.0f, yy, 1.0f);
    yy += t.h + 10.0f; }
  if (!medir) {
    // Measure first: the box goes under the text.
    float hTot = avisoConfianca(x, y, w, 1);
    gfx_cor((GfxRect){ x, y, w, hTot - 20.0f }, NV_RAIO_CARD, 1.0f, 0.60f, 0.0f, 0.12f);
    gfx_vidro_aro((GfxRect){ x, y, w, hTot - 20.0f }, NV_RAIO_CARD, 1.0f, 1.0f, 0.72f, 0.30f, 0.40f);
    { TxtLinha t = txt_linha_corta(TXT_HEADLINE, "Conecte-se apenas a um servidor de confiança", 255, 204, 128, 255, w - 40.0f);
      txt_desenhar_alpha(t, x + 20.0f, y + 20.0f, 1.0f); }
  }
  yy += txt_bloco_corta(TXT_CAPTION, qual, 190, 192, 200, x + 20.0f, yy, w - 40.0f, 34.0f, a, 4) + 8.0f;
  yy += txt_bloco_corta(TXT_CAPTION, "Quem opera o servidor pode receber as credenciais da sua conta e acessar os dados que você sincroniza por ele.",
                        190, 192, 200, x + 20.0f, yy, w - 40.0f, 34.0f, a, 4);
  h = yy - y + 20.0f;
  return h + 20.0f;
}

// The URL field of the CONECTAR dialog (InputField): the value, or the placeholder in grey.
static float campoUrl(float x, float y, float w, int medir) {
  GfxRect r = { x, y, w, CAMPO_H };
  float k = animFoco[F_CAMPO], ar, ag, ab;
  TxtLinha t;
  if (medir) return CAMPO_H + 24.0f;
  ajustes_acento(&ar, &ag, &ab);
  gfx_cor(r, NV_RAIO_CARD, 1.0f, 1.0f, 1.0f, anim_mistura(0.07f, 0.13f, k));
  if (k > 0.01f)
    gfx_vidro_aro((GfxRect){ r.x - 6, r.y - 6, r.w + 12, r.h + 12 }, NV_RAIO_CARD, 2.5f, ar, ag, ab, 0.95f * k);
  // The typed URL is the person's: no translation lookup (txt_linha would try one).
  if (url[0]) t = txt_linha_corta_familia(TXT_HEADLINE, url, 240, 242, 248, 255, w - 48.0f, txt_fonte_interface());
  else t = txt_linha_corta(TXT_HEADLINE, "https://backend.exemplo.com", 120, 122, 132, 255, w - 48.0f);
  txt_desenhar_alpha(t, x + 24.0f, y + (CAMPO_H - t.h) * 0.5f, 1.0f);
  ponteiro_alvo(r.x, r.y, r.w, r.h, ptDialogo, NULL, F_CAMPO, 0);
  return CAMPO_H + 24.0f;
}

// The dialog body (everything between the subtitle and the buttons). Measures with medir = 1.
static float corpo(float x, float y, float w, int medir) {
  float y0 = y;
  if (tela == TELA_CONECTAR) {
    y += campoUrl(x, y, w, medir);
  } else if (tela == TELA_REVISAR) {
    y += linhaDetalhe(x, y, w, 0.49f, 1.0f, 0.61f, "Backend encontrado", achado.backend, 0, medir);
    { float ar, ag, ab; ajustes_acento(&ar, &ag, &ab);
      y += linhaDetalhe(x, y, w, ar, ag, ab, "Configuração do cliente",
                        "Chave pública encontrada automaticamente", 1, medir); }
    y += 8.0f;
    y += avisoConfianca(x, y, w, medir);
  }
  y += caixaErro(x, y, w, medir);
  return y - y0;
}

static void textosDialogo(const char **titulo, const char **sub, const char **acao) {
  switch (tela) {
    case TELA_CONECTAR:
      *titulo = "Conectar a um servidor próprio";
      *sub = "Digite o endereço do backend informado pelo administrador do seu servidor.";
      *acao = buscando ? "Verificando…" : "Verificar servidor";
      break;
    case TELA_REVISAR:
      *titulo = "Revisar servidor próprio";
      *sub = "O documento de descoberta é válido. Conectar vai sair da conta do servidor atual. "
             "Confirme que este é um servidor seu ou de sua confiança.";
      *acao = pendente ? "Trocando…" : "Confio neste servidor";
      break;
    default:
      *titulo = "Usar o servidor oficial?";
      *sub = "Você vai sair da conta do servidor próprio e o app volta a usar o serviço oficial.";
      *acao = pendente ? "Trocando…" : "Usar o servidor oficial";
      break;
  }
}

static void desenharDialogo(void) {
  const char *titulo, *sub, *acao;
  float w = tela == TELA_REVISAR ? DLG_W_REVISAR : DLG_W, x, y, h, hSub, hCorpo, wi, bw;
  GfxRect tela_ = { 0, 0, NV_TELA_W, NV_TELA_H };
  TxtLinha t;
  if (w > NV_TELA_W - 2.0f * NV_MARGEM_X) w = NV_TELA_W - 2.0f * NV_MARGEM_X;
  wi = w - 2.0f * DLG_PAD;
  textosDialogo(&titulo, &sub, &acao);
  t = txt_linha_corta(TXT_TITULO3, titulo, 255, 255, 255, 255, wi);
  hSub = txt_bloco_corta(TXT_BODY, sub, 176, 178, 186, 0, 0, wi, 40.0f, 0.0f, 5);
  hCorpo = corpo(0, 0, wi, 1);
  h = DLG_PAD + t.h + 16.0f + hSub + 32.0f + hCorpo + BOTAO_H + DLG_PAD;
  x = (NV_TELA_W - w) * 0.5f;
  y = (NV_TELA_H - h) * 0.5f;
  if (y < 24.0f) y = 24.0f;
  // The dialog is the layer: nothing of the login behind it receives touch.
  ponteiro_camada();
  ponteiro_alvo(0, 0, NV_TELA_W, NV_TELA_H, NULL, NULL, 0, 0);
  gfx_cor(tela_, 0.0f, 0.02f, 0.03f, 0.05f, 0.78f * animAbre);
  gfx_cor_painel((GfxRect){ x, y, w, h }, NV_RAIO_CARD, 0.09f, 0.10f, 0.13f, 0.98f);
  gfx_vidro_aro((GfxRect){ x, y, w, h }, NV_RAIO_CARD, 1.0f, 1.0f, 1.0f, 1.0f, 0.10f);
  x += DLG_PAD;
  y += DLG_PAD;
  txt_desenhar_alpha(t, x, y, 1.0f);
  y += t.h + 16.0f;
  y += txt_bloco_corta(TXT_BODY, sub, 176, 178, 186, x, y, wi, 40.0f, 1.0f, 5) + 32.0f;
  y += corpo(x, y, wi, 0);
  bw = (wi - 24.0f) * 0.5f;
  pilulaFoco((GfxRect){ x, y, bw, BOTAO_H }, "Cancelar", animFoco[F_CANCELAR], !pendente,
             ptDialogo, F_CANCELAR);
  pilulaFoco((GfxRect){ x + bw + 24.0f, y, bw, BOTAO_H }, acao, animFoco[F_ACAO],
             tela == TELA_CONECTAR ? podeVerificar() : !pendente, ptDialogo, F_ACAO);
}

void lsrv_desenhar(void) {
  if (tela == TELA_MENU) desenharMenu();
  else if (tela >= TELA_CONECTAR) desenharDialogo();
}
