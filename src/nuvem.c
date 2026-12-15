#include "nuvem.h"
#include "rede.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <pthread.h>

#ifndef NV_SUPABASE_URL
#define NV_SUPABASE_URL ""
#endif
#ifndef NV_SUPABASE_ANON_KEY
#define NV_SUPABASE_ANON_KEY ""
#endif
#ifndef NV_TV_LOGIN_BASE
#define NV_TV_LOGIN_BASE ""
#endif
#ifndef NV_TRAKT_CLIENT_ID
#define NV_TRAKT_CLIENT_ID ""
#endif
#ifndef NV_TRAKT_CLIENT_SECRET
#define NV_TRAKT_CLIENT_SECRET ""
#endif
#ifndef NV_SIMKL_CLIENT_ID
#define NV_SIMKL_CLIENT_ID ""
#endif
#ifndef NV_SIMKL_APP
#define NV_SIMKL_APP "nuvio"
#endif

static char url[300]      = NV_SUPABASE_URL;
static char anon[1200]    = NV_SUPABASE_ANON_KEY;
static char baseLogin[300] = NV_TV_LOGIN_BASE;
// SELF-HOSTED SERVER (servidor.c). The build values (and art/nuvem.txt) are the
// "Nuvio Cloud" defaults and stay here untouched; nuvem_definir swaps the ACTIVE
// endpoint at runtime. The swap only happens while signed out, but the network
// threads (sync backoff, a login thread finishing) may still be formatting a URL:
// endTrava guards the three active buffers, and every request copies them first.
static char padUrl[300], padAnon[1200], padBase[300];

// THE OFFICIAL NUVIO SERVER, built in: a build that brings no -DNV_SUPABASE_URL/ANON_KEY (no
// local.properties) still opens on the official sign-in instead of "built without a server". The key
// is the PUBLIC publishable client key every official app ships; it is sent as `apikey` only, with
// Bearer reserved for a user token (as NuvioTV's AuthManager). A build that brings its own values wins.
// NV_SEM_OFICIAL turns the fallback off: tests that must run with no server at all.
#define NV_OFICIAL_URL      "https://api.nuvio.tv"
#define NV_OFICIAL_CHAVE    "sb_publishable_1Clq8rlTVACkdcZuqr6_AD__xUUC_EN"
#define NV_OFICIAL_TV_LOGIN "https://nuvio.tv/tv-login"
static int  modoProprio;
static pthread_mutex_t endTrava = PTHREAD_MUTEX_INITIALIZER;
static char traktCliente[128] = NV_TRAKT_CLIENT_ID;
static char traktSegredo[128] = NV_TRAKT_CLIENT_SECRET;
static char simklCliente[200] = NV_SIMKL_CLIENT_ID;
static char simklApp[80] = NV_SIMKL_APP;

// Freio: instante (em segundos) ate quando ninguem tenta, e quantas falhas
// seguidas ja aconteceram. O intervalo dobra a cada falha ate o teto — o mesmo
// desenho do syncBackoffPolicy do web.
#define FREIO_MIN   5
#define FREIO_MAX 300
static long freioAte = 0;
static int  falhas = 0;

static void tiraFim(char *s) {
  char *f = s + strlen(s);
  while (f > s && (f[-1] == '\n' || f[-1] == '\r' || f[-1] == ' ' || f[-1] == '\t')) *--f = 0;
}

int nuvem_configurar(const char *dirArte) {
  char caminho[600], linha[1200];
  FILE *f;
  if (dirArte && *dirArte) {
    snprintf(caminho, sizeof caminho, "%s/nuvem.txt", dirArte);
    f = fopen(caminho, "r");
    if (f) {
      if (fgets(linha, sizeof linha, f)) { tiraFim(linha); if (linha[0]) snprintf(url, sizeof url, "%s", linha); }
      if (fgets(linha, sizeof linha, f)) { tiraFim(linha); if (linha[0]) snprintf(anon, sizeof anon, "%s", linha); }
      if (fgets(linha, sizeof linha, f)) { tiraFim(linha); if (linha[0]) snprintf(baseLogin, sizeof baseLogin, "%s", linha); }
      fclose(f);
      printf("[nuvem] configuracao de art/nuvem.txt\n");
    }
  }
#ifndef NV_SEM_OFICIAL
  // Address and key go together: an official key never goes to another project's URL.
  if (!url[0] && !anon[0]) {
    snprintf(url, sizeof url, "%s", NV_OFICIAL_URL);
    snprintf(anon, sizeof anon, "%s", NV_OFICIAL_CHAVE);
    if (!baseLogin[0]) snprintf(baseLogin, sizeof baseLogin, "%s", NV_OFICIAL_TV_LOGIN);
    printf("[nuvem] servidor oficial embutido\n");
  }
#endif
  // Barra no fim quebraria toda concatenacao com o caminho da RPC: o web
  // normaliza a base do mesmo jeito.
  { char *fim = url + strlen(url);
    while (fim > url && fim[-1] == '/') *--fim = 0; }
  { char *fim = baseLogin + strlen(baseLogin);
    while (fim > baseLogin && fim[-1] == '/') *--fim = 0; }
  snprintf(padUrl, sizeof padUrl, "%s", url);
  snprintf(padAnon, sizeof padAnon, "%s", anon);
  snprintf(padBase, sizeof padBase, "%s", baseLogin);
  modoProprio = 0;

  if (!url[0] || !anon[0]) {
    // Dizer isto alto importa: sem configuracao o app nao "fica sem sync", ele
    // fica sem LOGIN, e a tela vai parecer quebrada sem explicar por que.
    printf("[nuvem] SEM CONFIGURACAO (url=%s chave=%s): login e sync desligados\n",
           url[0] ? "ok" : "vazia", anon[0] ? "ok" : "vazia");
    return 0;
  }
  printf("[nuvem] %s\n", url);
  return 1;
}

void nuvem_definir(const char *u, const char *chave, const char *base) {
  pthread_mutex_lock(&endTrava);
  if (u) {
    snprintf(url, sizeof url, "%s", u);
    snprintf(anon, sizeof anon, "%s", chave ? chave : "");
    snprintf(baseLogin, sizeof baseLogin, "%s", base ? base : "");
    modoProprio = 1;
  } else {
    snprintf(url, sizeof url, "%s", padUrl);
    snprintf(anon, sizeof anon, "%s", padAnon);
    snprintf(baseLogin, sizeof baseLogin, "%s", padBase);
    modoProprio = 0;
  }
  { char *fim = url + strlen(url);
    while (fim > url && fim[-1] == '/') *--fim = 0; }
  { char *fim = baseLogin + strlen(baseLogin);
    while (fim > baseLogin && fim[-1] == '/') *--fim = 0; }
  pthread_mutex_unlock(&endTrava);
  // The backoff belongs to the server that failed, not to the new one.
  nuvem_ok();
  printf("[nuvem] servidor ativo: %s\n", modoProprio ? "proprio" : "padrao");
}
int         nuvem_modo_proprio(void) { return modoProprio; }
int         nuvem_padrao_pronto(void) { return padUrl[0] && padAnon[0]; }
const char *nuvem_padrao_url(void) { return padUrl; }
const char *nuvem_padrao_anon(void) { return padAnon; }

// Copies the active endpoint under the lock (see endTrava).
static void endCopiar(char *u, size_t nu, char *a, size_t na) {
  pthread_mutex_lock(&endTrava);
  snprintf(u, nu, "%s", url);
  snprintf(a, na, "%s", anon);
  pthread_mutex_unlock(&endTrava);
}

// Supabase's new publishable keys (sb_publishable_...) are NOT JWTs: the gateway reads
// them from `apikey` alone, and sending one as a Bearer is refused as an invalid JWT.
// The legacy anon key IS a JWT and keeps going in both headers, as before.
int nuvem_chave_publicavel(const char *chave) {
  return chave && !strncmp(chave, "sb_publishable_", 15);
}
// "Authorization: Bearer ..." for this request, or "" when none should go out.
static void cabAutorizacao(char *dst, size_t n, const char *bearer, const char *chave) {
  if (bearer && *bearer) snprintf(dst, n, "Authorization: Bearer %s", bearer);
  else if (!nuvem_chave_publicavel(chave)) snprintf(dst, n, "Authorization: Bearer %s", chave);
  else dst[0] = 0;
}

const char *nuvem_ultimo_erro(void) { return rede_ultimo_erro(); }
int         nuvem_pronta(void)     { return url[0] && anon[0]; }
const char *nuvem_url(void)        { return url; }
const char *nuvem_anon(void)       { return anon; }
const char *nuvem_base_login(void) { return baseLogin; }
const char *nuvem_trakt_cliente(void) { return traktCliente; }
const char *nuvem_trakt_segredo(void) { return traktSegredo; }
const char *nuvem_simkl_cliente(void) { return simklCliente; }
const char *nuvem_simkl_app(void) { return simklApp; }

char *nuvem_post(const char *caminho, const char *corpoJson,
                 const char *bearer, int *status) {
  char completo[900];
  char cabApi[1300], cabAut[3100], u[300], a[1200];
  const char *cab[3];
  if (status) *status = 0;
  if (!nuvem_pronta() || !caminho) return NULL;
  endCopiar(u, sizeof u, a, sizeof a);

  snprintf(completo, sizeof completo, "%s%s%s", u,
           caminho[0] == '/' ? "" : "/", caminho);
  snprintf(cabApi, sizeof cabApi, "apikey: %s", a);
  cabAutorizacao(cabAut, sizeof cabAut, bearer, a);
  cab[0] = cabApi;
  cab[1] = cabAut[0] ? cabAut : NULL;
  cab[2] = NULL;
  // Content-Type: application/json ja e posto por rede_postar.
  return rede_postar_st(completo, 25, cab, corpoJson ? corpoJson : "{}", status);
}

char *nuvem_rpc_com(const char *funcao, const char *corpoJson,
                    const char *bearer, int *status) {
  char caminho[300];
  if (!funcao || !*funcao) return NULL;
  snprintf(caminho, sizeof caminho, "/rest/v1/rpc/%s", funcao);
  return nuvem_post(caminho, corpoJson, bearer, status);
}

void nuvem_url_escapar(const char *valor, char *dst, unsigned tam) {
  static const char *hex = "0123456789ABCDEF";
  unsigned w = 0;
  const unsigned char *p;
  if (!dst || tam == 0) return;
  dst[0] = 0;
  for (p = (const unsigned char *)(valor ? valor : ""); *p; p++) {
    int seguro = (*p >= 'a' && *p <= 'z') || (*p >= 'A' && *p <= 'Z') ||
                 (*p >= '0' && *p <= '9') || *p == '-' || *p == '_' ||
                 *p == '.' || *p == '~';
    if (seguro) {
      if (w + 2 > tam) break;
      dst[w++] = (char)*p;
    } else {
      if (w + 4 > tam) break;
      dst[w++] = '%';
      dst[w++] = hex[*p >> 4];
      dst[w++] = hex[*p & 15];
    }
  }
  dst[w] = 0;
}

char *nuvem_tabela(const char *tabela, const char *consulta,
                   const char *bearer, int *status) {
  char completo[1200], cabApi[1300], cabAut[3100], u[300], a[1200];
  const char *cab[3];
  if (status) *status = 0;
  if (!nuvem_pronta() || !tabela) return NULL;
  endCopiar(u, sizeof u, a, sizeof a);
  snprintf(completo, sizeof completo, "%s/rest/v1/%s%s%s", u, tabela,
           (consulta && *consulta) ? "?" : "", (consulta && *consulta) ? consulta : "");
  snprintf(cabApi, sizeof cabApi, "apikey: %s", a);
  cabAutorizacao(cabAut, sizeof cabAut, bearer, a);
  cab[0] = cabApi;
  cab[1] = cabAut[0] ? cabAut : NULL;
  cab[2] = NULL;
  return rede_baixar_st(completo, 25, cab, status);
}

// Casa (2026-12-12): one row of `addons`: PATCH (flag or address), POST (a new row, no
// query) or DELETE. Always row by row: pushing the whole list is what duplicated and erased
// addons across devices (#360), so there is no function here that replaces it.
char *nuvem_addon_linha(const char *metodo, const char *consulta, const char *body, const char *bearer,
                        unsigned prazo_ms, int *status) {
  char completo[52000], cabApi[1300], cabAut[3100], u[300], a[1200];
  const char *cab[5];
#ifndef __EMSCRIPTEN__
  RedePedido p = {0};
  RedeResposta r = {0};
#endif
  if (status) *status = 0;
  if (!nuvem_pronta() || !bearer || !*bearer) return NULL;
  // A PATCH or a DELETE with no filter would reach every row the account can see.
  if (strcmp(metodo, "POST") && (!consulta || !strstr(consulta, "url=eq."))) return NULL;
  endCopiar(u, sizeof u, a, sizeof a);
  snprintf(completo, sizeof completo, "%s/rest/v1/addons%s%s", u,
           consulta && *consulta ? "?" : "", consulta ? consulta : "");
  snprintf(cabApi, sizeof cabApi, "apikey: %s", a);
  snprintf(cabAut, sizeof cabAut, "Authorization: Bearer %s", bearer);
  cab[0] = cabApi; cab[1] = cabAut; cab[2] = "Content-Type: application/json";
  cab[3] = "Prefer: return=representation"; cab[4] = NULL;
#ifdef __EMSCRIPTEN__
  if (!strcmp(metodo, "POST")) return rede_postar_st(completo, prazo_ms / 1000, cab, body, status);
  if (!strcmp(metodo, "DELETE")) return rede_apagar(completo, prazo_ms / 1000, cab, status);
  return rede_patch_st(completo, prazo_ms / 1000, cab, body, status);
#else
  p.metodo = metodo; p.url = completo; p.cabecalhos = cab;
  p.corpo = body; p.n_corpo = body ? strlen(body) : 0; p.prazo_ms = prazo_ms;
  rede_pedir(&p, &r);
  if (status) *status = r.status;
  char *out = r.corpo; r.corpo = NULL;
  rede_resposta_limpar(&r);
  return out;
#endif
}

char *nuvem_addon_alternar(const char *consulta, int ativo, const char *bearer, unsigned prazo_ms, int *status) {
  return nuvem_addon_linha("PATCH", consulta, ativo ? "{\"enabled\":true}" : "{\"enabled\":false}",
                           bearer, prazo_ms, status);
}

int nuvem_erro_ausente(const char *corpoErro) {
  if (!corpoErro) return 0;
  return strstr(corpoErro, "PGRST202") != NULL ||
         strstr(corpoErro, "PGRST205") != NULL ||
         strstr(corpoErro, "Could not find the function") != NULL ||
         strstr(corpoErro, "Could not find the table") != NULL;
}

void nuvem_falhou(void) {
  int espera;
  if (falhas < 30) falhas++;
  espera = FREIO_MIN;
  { int i;
    for (i = 1; i < falhas && espera < FREIO_MAX; i++) espera *= 2; }
  if (espera > FREIO_MAX) espera = FREIO_MAX;
  freioAte = (long)time(NULL) + espera;
  printf("[nuvem] freio por %ds (falha %d)\n", espera, falhas);
}

void nuvem_ok(void) {
  falhas = 0;
  freioAte = 0;
}

int nuvem_freio_ativo(void) {
  return freioAte > (long)time(NULL);
}
