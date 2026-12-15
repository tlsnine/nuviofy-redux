#include "addonsui.h"
#include "idioma.h"
#include "descoberta.h"
#include "addons.h"
#include "gfx.h"
#include "text.h"
#include "layout.h"
#include "anim.h"
#include "sync.h"
#include "ajustes.h"
#include "ilha.h"
#include "addonslocal.h"
#include "sessao.h"
#include "fontefalha.h"
#include "streams.h"
#include "teclado.h"
#include "rede.h"
#include "js.h"
#include "addonurl.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <pthread.h>

#define LINHA_H   96.0f
#define LINHA_GAP  8.0f
#define LISTA_X   ajustes_conteudo_x()
#define LISTA_W  1120.0f
#define TOPO     (NV_MARGEM_Y + 118.0f)
#define BASE     (NV_TELA_H - NV_MARGEM_Y - 48.0f)
#define RAIO       0.13f

// Casa (2026-12-12): The owner could not add, change or remove an addon from the TV. The list is now
// [Adicionar addon] [addons...] [Sincronizar] [TV ao vivo], and OK on an addon opens its own page:
// [Usar este addon] [Alterar endereço] [Remover addon]. The account is changed row by row (sync.h).
#define PRIMEIRO 1            // visual row of the first addon
static int   foco, sair, aoVivo;
static int   nivel, armado, focoSalvo;
static char  alvoBase[NV_ADDON_URL_MAX];      // the open addon by address: a sync may reorder the list
static char  aviso[160];
// 1 when someone turned an addon on or off during this visit. See the note in
// addonsui_quer_sair.
static int   mexeu;
static float scrollY;
static float animFoco[128];

// --- THE ADDRESS IS READ BEFORE IT GOES TO THE ACCOUNT ---------------------------------------
// A typo would otherwise become a dead addon on every device. The manifest also gives the name.
typedef struct { unsigned geracao; int ok; char nome[64], de[NV_ADDON_URL_MAX]; char url[]; } Conferencia;
static pthread_mutex_t confTrava = PTHREAD_MUTEX_INITIALIZER;
static unsigned confGeracao;                  // the answer of an older question is thrown away
static int confRodando;
static Conferencia *confPronta;

static void *conferirFio(void *arg) {
  Conferencia *c = arg;
  size_t n = strlen(c->url) + 64;
  char *base = malloc(n), *pedido = malloc(n), *corpo = NULL;
  int st = 0;
  if (base && pedido) {
    nv_addon_base(c->url, base, n);
    if (base[0] && nv_addon_url(pedido, n, base, "/manifest.json") > 0 && pedido[0])
      corpo = rede_baixar_st(pedido, 15, NULL, &st);
  }
  if (corpo && st >= 200 && st < 300 && strstr(corpo, "\"resources\""))
    c->ok = js_texto_raiz(corpo, "name", c->nome, sizeof c->nome) && c->nome[0];
  free(corpo); free(base); free(pedido);
  pthread_mutex_lock(&confTrava);
  if (c->geracao == confGeracao) { confPronta = c; c = NULL; }
  pthread_mutex_unlock(&confTrava);
  free(c);
  return NULL;
}
static void verificarCancelar(void) {
  pthread_mutex_lock(&confTrava);
  confGeracao++; confRodando = 0;
  free(confPronta); confPronta = NULL;
  pthread_mutex_unlock(&confTrava);
}
static void verificar(const char *url, const char *de) {
  static const char *const ESQ[] = { "http://", "https://", "stremio://" };
  Conferencia *c;
  pthread_t fio;
  // The field opens with "https://": an address pasted after it brings its own scheme.
  for (int i = 0; i < 3; i++)
    if (!strncmp(url, "https://", 8) && !strncmp(url + 8, ESQ[i], strlen(ESQ[i]))) { url += 8; break; }
  if (strlen(url) < 12) { snprintf(aviso, sizeof aviso, "%s", i18n("O endereço não respondeu como um addon")); return; }
  c = calloc(1, sizeof *c + strlen(url) + 1);
  if (!c) return;
  strcpy(c->url, url);
  snprintf(c->de, sizeof c->de, "%s", de ? de : "");
  verificarCancelar();
  c->geracao = confGeracao;
  confRodando = 1;
  if (pthread_create(&fio, NULL, conferirFio, c)) {
    free(c); confRodando = 0;
    snprintf(aviso, sizeof aviso, "%s", i18n("O endereço não respondeu como um addon"));
    return;
  }
  pthread_detach(fio);
  snprintf(aviso, sizeof aviso, "%s", i18n("Conferindo o endereço…"));
}

void addonsui_abrir(void) {
  aoVivo = 0; foco = addons_n() > 0 ? PRIMEIRO : 0; sair = 0; mexeu = 0; scrollY = 0.0f;
  nivel = 0; armado = 0; aviso[0] = 0; alvoBase[0] = 0; verificarCancelar();
  // Probes here and not at startup: they are N network trips, and they only matter to
  // whoever opened this screen. Whoever has already answered is not asked again.
  addons_sondar_manifestos();
}

// TURNING AN ADDON ON ONLY COUNTED ON THE NEXT OPENING OF THE APP, and the report was this:
// "if I have the addons turned off and turn them on, they do not activate; I have to
// close the app and open it again".
//
// addons_alternar changes the list in memory; the change is ONLY for THIS TV (#360 one-way):
// the next pull brings the account's list over it. Neither of the two redoes
// discovery. Without a new cycle, the manifests are not read again and the
// home keeps the catalogs of the old set. desc_repetir() is what redoes the whole cycle, which is what this change really requires: reading the manifest of an addon that has just come in is not reordering a row.
//
// ON LEAVING THE SCREEN, not on each key: whoever turns five addons on at once pays one cycle and not five. The cycle takes ~20 s on this TV, so the difference is not theoretical.
int addonsui_quer_sair(void) {
  if (sair && mexeu) {
    mexeu = 0;
    // Local-only mode keeps the on/off of each addon on this TV (addonslocal.h); with an account
    // the sync carries it.
    if (sessao_local() && !sessao_logada()) addonslocal_gravar();
    desc_tirar_fileiras_de_addons_ausentes(); desc_repetir();
  }
  return sair;
}

// SYNC ADDONS (#360): the line after the addons (focus == n). Asks for the account's return right away, through the same usual cycle (sync.c, outside the frame thread); the result becomes an island notice (ilhasinais.c). With no account there is nothing to pull: the line explains instead of disappearing.
static void sincronizar(void) {
  if (!sessao_logada()) {
    ilha_avisar("sync-addons", ILHA_INFO, "aj_rotate-cw",
                i18n(sessao_local() ? "Sem conta, os addons ficam só nesta TV."
                                    : "Entre na conta Nuvio para sincronizar os addons."), 4000u, 0);
    return;
  }
  if (sync_manual_addons_rodando()) return;   // already on air: the button does not stack
  sync_manual_addons();
}

int addonsui_ao_vivo(void) { return aoVivo; }
int addonsui_addon_ao_vivo(int i) {
  char chave[FONTEFALHA_CHAVE];
  fontefalha_addon_chave(addons_base(i), chave, sizeof chave);
  return fontefalha_addon_ao_vivo(chave);
}
static void alternarAoVivo(int i) {
  char chave[FONTEFALHA_CHAVE];
  fontefalha_addon_chave(addons_base(i), chave, sizeof chave);
  if (!fontefalha_addon_definir_ao_vivo(chave, !fontefalha_addon_ao_vivo(chave))) {
    ilha_avisar("addon-live", ILHA_INFO, "aj_puzzle",
                i18n("Não foi possível agora. Tente novamente."), 4000u, 0);
    return;
  }
  stream_filtro_atualizar();
}
static int addonAberto(void) {
  for (int i = 0; i < addons_n(); i++) if (!strcmp(addons_base(i), alvoBase)) return i;
  return -1;
}
static int ultimaLinha(void) {
  int n = addons_n();
  if (nivel) return 2;
  return aoVivo ? (n > 0 ? n - 1 : 0) : n + PRIMEIRO + 1;
}
static void pedirEndereco(void) {
  teclado_contexto("Addons");
  teclado_abrir_com("Endereço do addon", "O link de instalação do addon. Ex.: exemplo.com/manifest.json",
                    TECLADO_LONGO,
                    "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789:/.-_?=&%#+~@", "https://");
}
static void dizer(int r, const char *feito) {
  const char *t = r == SYNC_ADD_OK ? feito :
                  r == SYNC_ADD_REPETIDO ? "Este addon já está na lista" :
                  r == SYNC_ADD_CHEIO ? "A lista está cheia" :
                  r == SYNC_ADD_ULTIMO ? "O último addon não pode ser removido" :
                  r == SYNC_ADD_SEM_CONTA ? "Entre na conta Nuvio para mudar os addons." :
                  "O endereço não respondeu como um addon";
  snprintf(aviso, sizeof aviso, "%s", i18n(t));
}
static void fecharAddon(void) { nivel = 0; armado = 0; foco = focoSalvo; }
static void abrirAddon(void) {
  int i = foco - PRIMEIRO;
  if (nivel || aoVivo || i < 0 || i >= addons_n()) return;
  snprintf(alvoBase, sizeof alvoBase, "%s", addons_base(i));
  focoSalvo = foco; nivel = 1; foco = 0; armado = 0; aviso[0] = 0;
}
static void ok(void) {
  int n = addons_n();
  if (aoVivo) { if (foco < n) alternarAoVivo(foco); return; }
  aviso[0] = 0;
  if (nivel) {
    int i = addonAberto();
    if (i < 0) { fecharAddon(); return; }
    if (foco == 0) { addons_alternar(i); mexeu = 1; }
    else if (confRodando) snprintf(aviso, sizeof aviso, "%s", i18n("Conferindo o endereço…"));
    else if (foco == 1) pedirEndereco();
    else if (!armado) { armado = 1; snprintf(aviso, sizeof aviso, "%s", i18n("OK de novo remove o addon")); }
    else {
      int r = sync_editar_addon(alvoBase, NULL, addons_nome(i));
      dizer(r, "Addon removido");
      armado = 0;
      if (r == SYNC_ADD_OK) { mexeu = 1; fecharAddon(); }
    }
    return;
  }
  if (foco == 0) {
    if (confRodando) snprintf(aviso, sizeof aviso, "%s", i18n("Conferindo o endereço…"));
    else if (!sessao_logada() && !sessao_local()) dizer(SYNC_ADD_SEM_CONTA, NULL);
    else pedirEndereco();
  }
  else if (foco == n + PRIMEIRO) sincronizar();
  else if (foco == n + PRIMEIRO + 1) { aoVivo = 1; foco = 0; scrollY = 0; }
  else abrirAddon();
}
void addonsui_evento(const SDL_Event *e) {
  int ultimo = ultimaLinha();
  if (teclado_aberto()) { teclado_evento(e); return; }
  if (foco > ultimo) foco = ultimo;
  if (e->type != SDL_KEYDOWN) return;
  switch (e->key.keysym.sym) {
    case SDLK_UP:     if (foco > 0) { foco--; armado = 0; } break;
    case SDLK_DOWN:   if (foco < ultimo) { foco++; armado = 0; } break;
    case SDLK_RETURN: case SDLK_KP_ENTER: ok(); break;
    case SDLK_RIGHT: abrirAddon(); break;
    case SDLK_AC_BACK: case SDLK_ESCAPE: case SDLK_BACKSPACE: case SDLK_LEFT:
      // The first Back gives up the check in the air: leaving would lose it without a word.
      if (confRodando) { verificarCancelar(); snprintf(aviso, sizeof aviso, "%s", i18n("Verificação cancelada")); break; }
      aviso[0] = 0;
      if (nivel) fecharAddon();
      else if (aoVivo) { aoVivo = 0; foco = addons_n() + PRIMEIRO + 1; scrollY = 0; }
      else sair = 1;
      break;
    default: break;
  }
}

// PONTEIRO (#99): a linha sob o cursor ganha o foco (a mesma variavel das
// setas). O desenho mora em ajustes_ux_ilha.inc (ajSubLista).
void addonsui_ponteiro(int i, int b) {
  (void)b;
  if (sair || teclado_aberto() || i < 0 || i > ultimaLinha() || i == foco) return;
  foco = i; armado = 0;
}
int addonsui_foco(void) { return foco; }

void addonsui_atualizar(float dt, Uint32 agora) {
  int i, n = addons_n();
  float alvo;
  Conferencia *c;
  if (teclado_aberto()) teclado_atualizar(dt, agora);
  if (teclado_resultado() == TECLADO_PRONTO) verificar(teclado_texto(), nivel ? alvoBase : NULL);
  pthread_mutex_lock(&confTrava);
  c = confPronta; confPronta = NULL;
  if (c) confRodando = 0;
  pthread_mutex_unlock(&confTrava);
  if (c) {
    int r = c->ok ? sync_editar_addon(c->de[0] ? c->de : NULL, c->url, c->nome) : SYNC_ADD_INVALIDO;
    dizer(r, c->de[0] ? "Endereço alterado" : "Addon adicionado");
    free(c);
    if (r == SYNC_ADD_OK) {
      mexeu = 1;
      addons_sondar_manifestos();
      if (nivel) fecharAddon();
      else foco = addons_n();                 // the new one, last of the addons
    }
  }
  if (nivel && addonAberto() < 0) fecharAddon();
  if (foco > ultimaLinha()) foco = ultimaLinha();
  n = addons_n();
  for (i = 0; i < n && i < 128; i++)
    animFoco[i] = anim_mola(animFoco[i], i == foco ? 1.0f : 0.0f, dt, NV_MOLA_FOCO);
  // Scrolling that keeps the focused line inside the useful area, as in Ajustes.
  alvo = (float)foco * (LINHA_H + LINHA_GAP);
  if (alvo - scrollY > BASE - TOPO - LINHA_H) scrollY = alvo - (BASE - TOPO - LINHA_H);
  if (alvo - scrollY < 0.0f) scrollY = alvo;
}

// "catalogo · fontes · legendas" with what the manifest answered. While the
// probe has not come back, saying "nao fornece" would be asserting what is not known.
static const char *capacidades(int i) {
  static char buf[96];
  // EACH PIECE GOES THROUGH i18n(): the assembled line ("Catálogo  ·  Fontes")
  // never matches any key, and that is how the addons screen ended up in Portuguese in the middle of the English interface (capture of 16/09).
  // Casa (2026-12-12): an add-on that is off is never probed, so "checking" stayed there forever.
  if (!addons_sondado(i)) return i18n(addons_ativo(i) ? "conferindo o manifesto…" : "Desligado");
  buf[0] = 0;
  if (addons_fornece(i, ADD_CATALOGO)) strcat(buf, i18n("Catálogo"));
  if (addons_fornece(i, ADD_STREAM)) {
    if (buf[0]) strcat(buf, "  ·  ");
    strcat(buf, i18n("Fontes"));
  }
  if (addons_fornece(i, ADD_LEGENDA)) {
    if (buf[0]) strcat(buf, "  ·  ");
    strcat(buf, i18n("Legendas"));
  }
  if (!buf[0]) snprintf(buf, sizeof buf, "%s", i18n("não fornece nada que este app use"));
  return buf;
}

// THE ADDONS SCREEN IN THE GLASS UI (Ajustes mockup, "addons" frame): the same arrangement of Ajustes islands, drawn by ajustes.c (which has the pieces).
void addonsui_desenhar(Uint32 agora) {
  AjAddonsVista v = { nivel, foco, nivel ? addonAberto() : foco - PRIMEIRO, armado, aviso };
  ajustes_desenhar_addons(&v);
  if (teclado_aberto()) teclado_desenhar(agora);
}

#ifdef AJUSTES_TESTE
void addonsui_teste_foco(int f) { foco = f; }
#endif
