#include "servidor.h"
#include "nuvem.h"
#include "sessao.h"
#include "dados.h"
#include "rede.h"
#include "js.h"
#include "jsw.h"
#include "idioma.h"
#include <ctype.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define ARQ_SERVIDOR "servidor.json"
#define WELL_KNOWN   "/.well-known/nuvio"
#define PRAZO_S      10

// Messages (Portuguese i18n keys). The same set, and the same wording, as NuvioTV's
// custom_server_error_* strings.
#define E_URL       "Digite um endereço de backend HTTP ou HTTPS válido."
#define E_OF_ATIVO  "%s é o servidor oficial e já está selecionado."
#define E_OF_VOLTAR "%s é o servidor oficial. Feche esta janela e escolha Usar o servidor oficial para voltar."
#define E_CONEXAO   "Não foi possível acessar o endereço de descoberta. Confira o endereço e se o servidor está no ar."
#define E_HTTP      "O endereço de descoberta respondeu HTTP %d."
#define E_GRANDE    "O documento de descoberta é maior que o permitido."
#define E_DOC       "O servidor devolveu um documento de descoberta inválido."
#define E_VERSAO    "Esta versão do documento de descoberta não é suportada."
#define E_SERVICO   "O documento de descoberta não é deste app."
#define E_NAOPROP   "O documento de descoberta não identifica um servidor próprio."
#define E_CONFIG    "O documento de descoberta não tem um endereço de backend ou chave pública válidos."
#define E_AUTH      "O servidor não anuncia nenhum modo de entrar suportado."

static void (*esquecerConta)(void);

// ACTIVE custom server (everything empty when official). Written only by the main loop
// (servidor_aplicar_*, servidor_carregar); the network threads read nuvem.c, not this.
static int  proprio;
static char endereco[SRV_URL_MAX];
static char backend[SRV_URL_MAX];
static char chave[SRV_CHAVE_MAX];
static char baseQr[SRV_URL_MAX + 16];
static int  temQr, temEmail;

static void poeErro(char *erro, size_t n, const char *msg) {
  if (erro && n) snprintf(erro, n, "%s", i18n(msg));
}

// ---------------------------------------------------------------- pure

int servidor_normalizar_url(const char *bruto, char *dst, size_t tam, char *erro, size_t errTam) {
  char tmp[SRV_URL_MAX + 16];
  const char *ini, *sep, *host, *fimHost;
  size_t n, i, k = strlen(WELL_KNOWN);
  if (!dst || !tam) return 0;
  dst[0] = 0;
  if (!bruto) bruto = "";
  ini = bruto;
  while (*ini && isspace((unsigned char)*ini)) ini++;
  n = strlen(ini);
  while (n && isspace((unsigned char)ini[n - 1])) n--;
  if (!n) { poeErro(erro, errTam, E_URL); return 0; }
  for (i = 0; i < n; i++) {
    unsigned char c = (unsigned char)ini[i];
    // A space or control character in the middle would split the HTTP request line; '?' and
    // '#' would swallow the path we append (/.well-known/nuvio, /rest/v1/...).
    if (c <= 0x20 || c == 0x7f || c == '"' || c == '\\' || c == '?' || c == '#' || c == '<' || c == '>') {
      poeErro(erro, errTam, E_URL);
      return 0;
    }
  }
  sep = strstr(ini, "://");
  if (sep && (size_t)(sep - ini) < n) {
    size_t lenEsq = (size_t)(sep - ini);
    int https = lenEsq == 5 && !strncasecmp(ini, "https", 5);
    int http  = lenEsq == 4 && !strncasecmp(ini, "http", 4);
    if ((!https && !http) || n >= sizeof tmp) { poeErro(erro, errTam, E_URL); return 0; }
    // The scheme in lowercase: "HTTPS://" typed on a TV keyboard is still https.
    snprintf(tmp, sizeof tmp, "%s%.*s", https ? "https" : "http", (int)(n - lenEsq), sep);
  } else {
    if (n + 8 >= sizeof tmp) { poeErro(erro, errTam, E_URL); return 0; }
    snprintf(tmp, sizeof tmp, "https://%.*s", (int)n, ini);
  }
  n = strlen(tmp);
  while (n && tmp[n - 1] == '/') tmp[--n] = 0;
  // Pasting the discovery address itself is fine: the app appends it again.
  if (n > k && !strcasecmp(tmp + n - k, WELL_KNOWN)) { n -= k; tmp[n] = 0; }
  while (n && tmp[n - 1] == '/') tmp[--n] = 0;
  host = strstr(tmp, "://") + 3;
  fimHost = strchr(host, '/');
  if (!fimHost) fimHost = host + strlen(host);
  // user:password@host would send credentials in the URL (NuvioTV refuses it too).
  if (memchr(host, '@', (size_t)(fimHost - host))) { poeErro(erro, errTam, E_URL); return 0; }
  if (!*host || *host == '/' || *host == ':') { poeErro(erro, errTam, E_URL); return 0; }
  if (n >= tam || n >= SRV_URL_MAX) { poeErro(erro, errTam, E_URL); return 0; }
  memcpy(dst, tmp, n + 1);
  return 1;
}

int servidor_chave_valida(const char *c) {
  const unsigned char *p;
  if (!c || !*c || strlen(c) >= SRV_CHAVE_MAX) return 0;
  for (p = (const unsigned char *)c; *p; p++)
    if (*p <= 0x20 || *p >= 0x7f || *p == '"' || *p == '\\') return 0;
  return 1;
}

// Host (lowercase) and port of an http(s) URL. 0 when it cannot be read.
static int hostPorta(const char *url, char *host, size_t tam, int *porta) {
  const char *p, *f, *dp;
  size_t n;
  int https;
  if (!url || !(p = strstr(url, "://"))) return 0;
  https = (size_t)(p - url) == 5 && !strncasecmp(url, "https", 5);
  p += 3;
  f = p + strcspn(p, "/?#");
  if (*p == '[') {                                   // [::1]:port
    const char *fe = memchr(p, ']', (size_t)(f - p));
    if (!fe) return 0;
    n = (size_t)(fe - p - 1);
    if (n + 1 > tam) return 0;
    memcpy(host, p + 1, n);
    dp = fe[1] == ':' ? fe + 1 : NULL;
  } else {
    dp = memchr(p, ':', (size_t)(f - p));
    n = (size_t)((dp ? dp : f) - p);
    if (n + 1 > tam) return 0;
    memcpy(host, p, n);
  }
  host[n] = 0;
  for (n = 0; host[n]; n++) host[n] = (char)tolower((unsigned char)host[n]);
  *porta = dp ? atoi(dp + 1) : https ? 443 : 80;
  return host[0] != 0;
}

int servidor_url_segura(const char *url) { return url && !strncasecmp(url, "https://", 8); }

int servidor_host_publico(const char *url) {
  char h[256];
  int porta, a, b, c, d;
  size_t n;
  if (!hostPorta(url, h, sizeof h, &porta)) return 1;
  n = strlen(h);
  if (!strcmp(h, "localhost") || !strcmp(h, "::1")) return 0;
  if (n > 6 && !strcmp(h + n - 6, ".local")) return 0;
  if (!strncmp(h, "127.", 4) || !strncmp(h, "10.", 3) || !strncmp(h, "192.168.", 8)) return 0;
  if (sscanf(h, "%d.%d.%d.%d", &a, &b, &c, &d) == 4) {
    if (a == 172 && b >= 16 && b <= 31) return 0;
    if (a == 169 && b == 254) return 0;
  }
  return 1;
}

int servidor_e_oficial(const char *url) {
  char a[256], b[256];
  int pa, pb;
  if (!nuvem_padrao_pronto()) return 0;
  if (!hostPorta(url, a, sizeof a, &pa) || !hostPorta(nuvem_padrao_url(), b, sizeof b, &pb)) return 0;
  return pa == pb && !strcmp(a, b);
}

// `"nome": true|false` inside [ini,fim): 1, 0, or -1 when absent or of another type.
static int booleano(const char *ini, const char *fim, const char *nome) {
  char pad[64];
  const char *p;
  size_t k;
  snprintf(pad, sizeof pad, "\"%s\"", nome);
  k = strlen(pad);
  for (p = ini; p && p < fim && (p = strstr(p, pad)) && p < fim; p += k) {
    const char *v = p + k;
    while (v < fim && isspace((unsigned char)*v)) v++;
    if (v >= fim || *v != ':') continue;
    v++;
    while (v < fim && isspace((unsigned char)*v)) v++;
    if (fim - v >= 4 && !strncmp(v, "true", 4)) return 1;
    if (fim - v >= 5 && !strncmp(v, "false", 5)) return 0;
    return -1;
  }
  return -1;
}

// The object under a root key ("capabilities", "features"): 1 with [*o, *oFim), 0 when absent,
// -1 when the key is there but is not an object.
static int objeto(const char *p, const char *fim, const char *nome, const char **o, const char **oFim) {
  char aspas[48];
  const char *k, *a;
  snprintf(aspas, sizeof aspas, "\"%s\"", nome);
  if (!js_tem(p, fim, nome) || !(k = strstr(p, aspas)) || k >= fim) return 0;
  a = strchr(k, '{');
  if (!a || a >= fim || !(*oFim = js_fim(a)) || *oFim > fim) return -1;
  // Only blanks and the colon between the key and the brace: otherwise it is not this key's value.
  for (k += strlen(aspas); k < a; k++) if (*k != ':' && !isspace((unsigned char)*k)) return -1;
  *o = a;
  return 1;
}

// TWO SHAPES ARE ACCEPTED. NuvioTV's (NuvioMedia/self-host): version, service "nuvio", self_hosted,
// backend_url, publishable_key, capabilities {email_password_auth, tv_login}. And the one forks and
// hubs serve (Unitas Hub...): backend_url, anon_key and/or publishable_key, optional name, version and
// features {auth, sync, addons}. Only backend_url and a key are required; a field that IS present must
// still say the right thing (version 1, service nuvio, self_hosted true), so a document that claims to
// be something else is still refused.
int servidor_ler_descoberta(const char *json, ServidorDesc *d, char *erro, size_t errTam) {
  char servico[64] = "", url[SRV_URL_MAX + 16] = "";
  const char *p, *fim, *o = NULL, *oFim = NULL;
  int temCap, temFeat;
  if (!d) return 0;
  memset(d, 0, sizeof *d);
  p = json;
  while (p && *p && isspace((unsigned char)*p)) p++;
  if (!p || *p != '{' || !(fim = js_fim(p))) { poeErro(erro, errTam, E_DOC); return 0; }
  if (!js_tem(p, fim, "backend_url") || (!js_tem(p, fim, "publishable_key") && !js_tem(p, fim, "anon_key"))) {
    poeErro(erro, errTam, E_DOC);
    return 0;
  }
  if (js_tem(p, fim, "version") && js_num(p, fim, "version", 0) != 1) { poeErro(erro, errTam, E_VERSAO); return 0; }
  if (js_tem(p, fim, "service") &&
      (!js_texto_raiz(p, "service", servico, sizeof servico) || strcasecmp(servico, "nuvio"))) {
    poeErro(erro, errTam, E_SERVICO);
    return 0;
  }
  if (js_tem(p, fim, "self_hosted") && booleano(p, fim, "self_hosted") != 1) {
    poeErro(erro, errTam, E_NAOPROP);
    return 0;
  }
  // backend_url: http(s), no credentials, query or fragment (the normalizer refuses all three, and
  // strips the trailing slashes that would make "//auth/v1").
  if (!js_texto_raiz(p, "backend_url", url, sizeof url) ||
      !servidor_normalizar_url(url, d->backend, sizeof d->backend, NULL, 0)) {
    memset(d, 0, sizeof *d);
    poeErro(erro, errTam, E_CONFIG);
    return 0;
  }
  // publishable_key first (the newer name), anon_key for older forks.
  if (!js_texto_raiz(p, "publishable_key", d->chave, sizeof d->chave) || !d->chave[0])
    js_texto_raiz(p, "anon_key", d->chave, sizeof d->chave);
  if (!d->chave[0] || !servidor_chave_valida(d->chave)) {
    memset(d, 0, sizeof *d);
    poeErro(erro, errTam, E_CONFIG);
    return 0;
  }
  temCap = objeto(p, fim, "capabilities", &o, &oFim);
  if (temCap < 0) { memset(d, 0, sizeof *d); poeErro(erro, errTam, E_DOC); return 0; }
  if (temCap) {
    // NuvioTV's shape: absent = off (DiscoveryCapabilities defaults to false).
    d->email = booleano(o, oFim, "email_password_auth") == 1;
    d->qr = booleano(o, oFim, "tv_login") == 1;
  } else {
    // The hub shape: features.auth, on unless it says false; no features at all = everything on.
    temFeat = objeto(p, fim, "features", &o, &oFim);
    if (temFeat < 0) { memset(d, 0, sizeof *d); poeErro(erro, errTam, E_DOC); return 0; }
    d->email = d->qr = !temFeat || booleano(o, oFim, "auth") != 0;
  }
  if (!d->email && !d->qr) {
    memset(d, 0, sizeof *d);
    poeErro(erro, errTam, E_AUTH);
    return 0;
  }
  if (erro && errTam) erro[0] = 0;
  return 1;
}

// ---------------------------------------------------------------- state

void servidor_ao_trocar(void (*f)(void)) { esquecerConta = f; }
int  servidor_proprio(void)   { return proprio; }
const char *servidor_endereco(void) { return proprio ? endereco : ""; }
int  servidor_tem_qr(void)    { return proprio ? temQr && baseQr[0] : nuvem_base_login()[0] != 0; }
int  servidor_tem_email(void) { return proprio ? temEmail : 1; }

static void copiaHost(const char *url, char *dst, size_t tam) {
  const char *p = url && strstr(url, "://") ? strstr(url, "://") + 3 : url ? url : "";
  size_t n = 0;
  if (!dst || !tam) return;
  while (p[n] && p[n] != '/' && n + 1 < tam) { dst[n] = p[n]; n++; }
  dst[n] = 0;
}
void servidor_host(char *dst, size_t tam) { copiaHost(proprio ? endereco : nuvem_url(), dst, tam); }
void servidor_host_oficial(char *dst, size_t tam) { copiaHost(nuvem_padrao_url(), dst, tam); }

// The QR approval page: <backend>/tv-login (NuvioTV tvLoginWebBaseUrl). The server only demands
// that it contain "/tv-login" and answers web_url = base + "?code=...". Empty without tv_login.
static void montarBaseQr(char *dst, size_t tam, const char *b, int qr) {
  if (!qr) dst[0] = 0;
  else snprintf(dst, tam, "%s/tv-login", b);
}

static void gravar(void) {
  Jsw w;
  if (!proprio) { dados_apagar(ARQ_SERVIDOR); return; }   // official = no file
  jsw_iniciar(&w);
  jsw_obj_ini(&w);
  jsw_ci(&w, "schema_version", 2);
  jsw_cs(&w, "server_mode", "self_hosted");
  jsw_cs(&w, "custom_server_url", endereco);
  jsw_cs(&w, "backend_url", backend);
  jsw_cs(&w, "publishable_key", chave);
  jsw_ci(&w, "tv_login", temQr);
  jsw_ci(&w, "email_login", temEmail);
  jsw_obj_fim(&w);
  dados_gravar(ARQ_SERVIDOR, jsw_texto_final(&w));
  jsw_livre(&w);
}

static void ativar(void) {
  if (proprio) nuvem_definir(backend, chave, baseQr);
  else nuvem_definir(NULL, NULL, NULL);
}

void servidor_carregar(void) {
  char *b = dados_ler(ARQ_SERVIDOR), modo[32] = "";
  char e[SRV_URL_MAX + 16] = "", u[SRV_URL_MAX + 16] = "";
  static char k[SRV_CHAVE_MAX + 16];
  if (!b) return;
  k[0] = 0;
  js_texto_raiz(b, "server_mode", modo, sizeof modo);
  js_texto_raiz(b, "custom_server_url", e, sizeof e);
  js_texto_raiz(b, "backend_url", u, sizeof u);
  js_texto_raiz(b, "publishable_key", k, sizeof k);
  temQr = js_num(b, NULL, "tv_login", 0) != 0;
  temEmail = js_num(b, NULL, "email_login", 0) != 0;
  free(b);
  if (strcmp(modo, "self_hosted")) { temQr = temEmail = 0; dados_apagar(ARQ_SERVIDOR); return; }
  // A half file never becomes a server: the session saved next to it belongs to SOME server,
  // and guessing which one would send its token to the wrong place. Back to official, logged out.
  if (!servidor_normalizar_url(u, backend, sizeof backend, NULL, 0) ||
      !servidor_normalizar_url(e[0] ? e : u, endereco, sizeof endereco, NULL, 0) ||
      !servidor_chave_valida(k) || (!temQr && !temEmail)) {
    printf("[servidor] servidor.json incompleto: voltando ao oficial, sem sessao\n");
    proprio = 0; temQr = temEmail = 0;
    backend[0] = endereco[0] = 0;
    // Only the session: this runs at startup, before Trakt, profiles and sync are loaded,
    // and the session is the one thing tied to the unknown server.
    sessao_sair();
    dados_apagar(ARQ_SERVIDOR);
    return;
  }
  snprintf(chave, sizeof chave, "%s", k);
  montarBaseQr(baseQr, sizeof baseQr, backend, temQr);
  proprio = 1;
  ativar();
  printf("[servidor] servidor proprio restaurado\n");
}

static void trocar(void) {
  if (esquecerConta) esquecerConta();
}

void servidor_esquecer(void) {
  if (!proprio && !temQr && !temEmail) { dados_apagar(ARQ_SERVIDOR); return; }
  // Only called with nobody signed in: what may be left is the private server's ANONYMOUS token
  // (the QR flow's first step), which must never reach the official server.
  if (proprio && !sessao_logada()) sessao_sair();
  proprio = 0;
  endereco[0] = backend[0] = chave[0] = baseQr[0] = 0;
  temQr = temEmail = 0;
  ativar();
  dados_apagar(ARQ_SERVIDOR);
  printf("[servidor] de volta ao oficial\n");
}

int servidor_aplicar_nuvem(void) {
  int mudou = proprio;
  if (mudou) trocar();
  proprio = 0;
  endereco[0] = backend[0] = chave[0] = baseQr[0] = 0;
  temQr = temEmail = 0;
  ativar();
  gravar();
  return mudou;
}

int servidor_aplicar_proprio(const char *hub, const ServidorDesc *d, char *erro, size_t errTam) {
  char h[SRV_URL_MAX], b[SRV_URL_MAX];
  int mudou;
  if (!d || !servidor_chave_valida(d->chave) || (!d->qr && !d->email)) {
    poeErro(erro, errTam, E_CONFIG);
    return 0;
  }
  if (!servidor_normalizar_url(d->backend, b, sizeof b, NULL, 0)) { poeErro(erro, errTam, E_CONFIG); return 0; }
  if (!servidor_normalizar_url(hub && *hub ? hub : b, h, sizeof h, erro, errTam)) return 0;
  // The session is tied to the API and the key (the GoTrue that signed it). The typed address
  // changing alone does not invalidate a token.
  mudou = !proprio || strcmp(backend, b) || strcmp(chave, d->chave);
  if (mudou) trocar();
  proprio = 1;
  snprintf(endereco, sizeof endereco, "%s", h);
  snprintf(backend, sizeof backend, "%s", b);
  snprintf(chave, sizeof chave, "%s", d->chave);
  temQr = d->qr;
  temEmail = d->email;
  montarBaseQr(baseQr, sizeof baseQr, backend, temQr);
  ativar();
  gravar();
  if (erro && errTam) erro[0] = 0;
  return 1;
}

// ---------------------------------------------------------------- discovery

// GET with redirects (never https -> http), at most SRV_DOC_MAX bytes. 1 = transport ok
// (*st has the status, *corpo the body); 0 = no answer. -1 = the body was too large.
static int baixar(const char *url, int *st, char **corpo) {
  static const char *const cab[] = { "Accept: application/json", NULL };
  RedePedido p;
  RedeResposta r;
  *st = 0; *corpo = NULL;
  memset(&p, 0, sizeof p);
  p.url = url;
  p.cabecalhos = cab;
  p.prazo_ms = PRAZO_S * 1000u;
  p.max_bytes = SRV_DOC_MAX;
  p.seguir = 1;
  if (rede_pedir(&p, &r) || r.erro != REDE_INDISPONIVEL) {
    int res = r.erro == REDE_LIMITE_CORPO ? -1 : r.erro == REDE_OK && r.status ? 1 : 0;
    if (res == 1) {
      *st = r.status;
      *corpo = malloc(r.n_corpo + 1);
      if (*corpo) { if (r.n_corpo) memcpy(*corpo, r.corpo, r.n_corpo); (*corpo)[r.n_corpo] = 0; }
      else res = 0;
    } else if (res == 0) {
      printf("[servidor] descoberta sem resposta (erro %d)\n", (int)r.erro);
    }
    rede_resposta_limpar(&r);
    return res;
  }
  rede_resposta_limpar(&r);
  // No libcurl here (Android's HttpURLConnection fallback, the browser build): the simple GET,
  // which follows redirects with the platform's own rules, and the cap checked afterwards.
  *corpo = rede_baixar_st(url, PRAZO_S, cab, st);
  if (!*corpo || !*st) {
    free(*corpo); *corpo = NULL;
    printf("[servidor] descoberta sem resposta (%s)\n", rede_ultimo_erro());
    return 0;
  }
  if (strlen(*corpo) > SRV_DOC_MAX) { free(*corpo); *corpo = NULL; return -1; }
  return 1;
}

// `ativoProprio`: whether a custom server was active when the discovery was asked for (picks
// the wording of the "this is the official server" error).
static int descobrir(const char *bruto, int ativoProprio, char *hub, size_t tamHub, ServidorDesc *d,
                     char *erro, size_t errTam) {
  char h[SRV_URL_MAX], url[SRV_URL_MAX + 32];
  char *corpo = NULL;
  int st = 0, ok;
  if (d) memset(d, 0, sizeof *d);
  if (!servidor_normalizar_url(bruto, h, sizeof h, erro, errTam)) return 0;
  if (hub && tamHub) snprintf(hub, tamHub, "%s", h);
  if (servidor_e_oficial(h)) {
    char of[160];
    servidor_host_oficial(of, sizeof of);
    if (erro && errTam) snprintf(erro, errTam, i18n(ativoProprio ? E_OF_VOLTAR : E_OF_ATIVO), of);
    return 0;
  }
  snprintf(url, sizeof url, "%s%s", h, WELL_KNOWN);
  ok = baixar(url, &st, &corpo);
  if (ok < 0) { poeErro(erro, errTam, E_GRANDE); return 0; }
  if (!ok) { poeErro(erro, errTam, E_CONEXAO); return 0; }
  if (st < 200 || st > 299) {
    free(corpo);
    if (erro && errTam) snprintf(erro, errTam, i18n(E_HTTP), st);
    return 0;
  }
  ok = servidor_ler_descoberta(corpo, d, erro, errTam);
  free(corpo);
  printf("[servidor] descoberta %s\n", ok ? "ok" : "recusada");
  return ok;
}

int servidor_descobrir_agora(const char *bruto, char *hub, size_t tamHub, ServidorDesc *d,
                             char *erro, size_t errTam) {
  return descobrir(bruto, proprio, hub, tamHub, d, erro, errTam);
}

// The thread's result is published under `trava`, tagged with the generation it was asked
// for: a cancel (BACK) bumps `geracao`, and an answer from an older generation is dropped.
static pthread_mutex_t trava = PTHREAD_MUTEX_INITIALIZER;
static int      descEstado;
static unsigned geracao;
static char     pedidoBruto[SRV_URL_MAX + 16];
static int      pedidoProprio;
static char     resHub[SRV_URL_MAX];
static ServidorDesc resDesc;
static char     resErro[SRV_ERRO_MAX];

static void *rotina(void *arg) {
  unsigned g = (unsigned)(size_t)arg;
  char bruto[SRV_URL_MAX + 16], h[SRV_URL_MAX], e[SRV_ERRO_MAX];
  // Heap, not static: after a cancel a second discovery may run while this one is still
  // waiting for its timeout. ~1.4 KB off the (small, on some TVs) thread stack.
  ServidorDesc *d = calloc(1, sizeof *d);
  int ok = 0, pp;
  pthread_mutex_lock(&trava);
  snprintf(bruto, sizeof bruto, "%s", pedidoBruto);
  pp = pedidoProprio;
  pthread_mutex_unlock(&trava);
  h[0] = e[0] = 0;
  if (d) ok = descobrir(bruto, pp, h, sizeof h, d, e, sizeof e);
  else poeErro(e, sizeof e, E_CONEXAO);
  pthread_mutex_lock(&trava);
  if (g == geracao) {
    snprintf(resHub, sizeof resHub, "%s", h);
    if (d) resDesc = *d;
    snprintf(resErro, sizeof resErro, "%s", e);
    descEstado = ok ? SRV_DESC_OK : SRV_DESC_ERRO;
  }
  pthread_mutex_unlock(&trava);
  if (d) { memset(d, 0, sizeof *d); free(d); }
  return NULL;
}

int servidor_descobrir(const char *bruto, char *erro, size_t errTam) {
  char h[SRV_URL_MAX];
  pthread_t t;
  unsigned g;
  if (!servidor_normalizar_url(bruto, h, sizeof h, erro, errTam)) return 0;
  pthread_mutex_lock(&trava);
  if (descEstado == SRV_DESC_BUSCANDO) { pthread_mutex_unlock(&trava); return 0; }
  snprintf(pedidoBruto, sizeof pedidoBruto, "%s", h);
  pedidoProprio = proprio;
  g = ++geracao;
  descEstado = SRV_DESC_BUSCANDO;
  pthread_mutex_unlock(&trava);
  if (pthread_create(&t, NULL, rotina, (void *)(size_t)g) != 0) {
    pthread_mutex_lock(&trava);
    descEstado = SRV_DESC_PARADO;
    pthread_mutex_unlock(&trava);
    poeErro(erro, errTam, E_CONEXAO);
    return 0;
  }
  pthread_detach(t);
  return 1;
}

int servidor_descoberta_estado(void) {
  int e;
  pthread_mutex_lock(&trava);
  e = descEstado;
  pthread_mutex_unlock(&trava);
  return e;
}

int servidor_descoberta_pegar(char *hub, size_t tamHub, ServidorDesc *d, char *erro, size_t errTam) {
  int ok = 0;
  pthread_mutex_lock(&trava);
  if (descEstado == SRV_DESC_OK || descEstado == SRV_DESC_ERRO) {
    ok = descEstado == SRV_DESC_OK;
    if (hub && tamHub) snprintf(hub, tamHub, "%s", resHub);
    if (d) *d = resDesc;
    if (erro && errTam) snprintf(erro, errTam, "%s", resErro);
    memset(&resDesc, 0, sizeof resDesc);
    descEstado = SRV_DESC_PARADO;
  }
  pthread_mutex_unlock(&trava);
  return ok;
}

void servidor_descoberta_cancelar(void) {
  pthread_mutex_lock(&trava);
  geracao++;
  // A thread still in flight keeps running to its timeout, but its answer is dropped: a new
  // discovery may start right away.
  descEstado = SRV_DESC_PARADO;
  pthread_mutex_unlock(&trava);
}
