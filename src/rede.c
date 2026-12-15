#include "rede.h"
#ifdef NV_ANDROID
#include "android.h"
#endif
#include "negcache.h"
#include "addonurl.h"
#include "mediaurl.h"
#include "negcache.inc"
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <dlfcn.h>
#include <time.h>
#include <limits.h>
#include <ctype.h>

/* Jobs do not depend on TLS or on the old per-thread controls. The group is
 * retained by the jobs, and the request retains its job until it finishes. */
struct RedeGrupo {
  pthread_mutex_t trava;
  unsigned refs;
  uint64_t geracao;
  int cancelado;
};
struct RedeJob {
  RedeGrupo *grupo;
  unsigned refs;
  uint64_t geracao;
  int cancelado; /* protected by the group lock */
};
RedeGrupo *rede_grupo_criar(void) {
  RedeGrupo *g = calloc(1, sizeof *g);
  if (!g) return NULL;
  if (pthread_mutex_init(&g->trava, NULL)) { free(g); return NULL; }
  g->refs = 1; g->geracao = 1;
  return g;
}
void rede_grupo_soltar(RedeGrupo *g) {
  if (g && __sync_sub_and_fetch(&g->refs, 1) == 0) {
    pthread_mutex_destroy(&g->trava); free(g);
  }
}
uint64_t rede_grupo_avancar(RedeGrupo *g) {
  uint64_t v;
  if (!g) return 0;
  pthread_mutex_lock(&g->trava);
  if (g->geracao == UINT64_MAX) g->cancelado = 1;
  else g->geracao++;
  v = g->geracao;
  pthread_mutex_unlock(&g->trava);
  return v;
}
void rede_grupo_cancelar(RedeGrupo *g) {
  if (!g) return;
  pthread_mutex_lock(&g->trava); g->cancelado = 1;
  pthread_mutex_unlock(&g->trava);
}
RedeJob *rede_job_criar(RedeGrupo *g) {
  RedeJob *j;
  if (!g) return NULL;
  j = calloc(1, sizeof *j);
  if (!j) return NULL;
  __sync_add_and_fetch(&g->refs, 1);
  pthread_mutex_lock(&g->trava);
  j->geracao = g->geracao; j->cancelado = g->cancelado;
  pthread_mutex_unlock(&g->trava);
  j->grupo = g; j->refs = 1;
  return j;
}
void rede_job_reter(RedeJob *j) { if (j) __sync_add_and_fetch(&j->refs, 1); }
void rede_job_soltar(RedeJob *j) {
  if (j && __sync_sub_and_fetch(&j->refs, 1) == 0) {
    rede_grupo_soltar(j->grupo); free(j);
  }
}
void rede_job_cancelar(RedeJob *j) {
  if (!j) return;
  pthread_mutex_lock(&j->grupo->trava); j->cancelado = 1;
  pthread_mutex_unlock(&j->grupo->trava);
}
RedeErro rede_job_estado(RedeJob *j) {
  RedeErro e = REDE_OK;
  if (!j) return e;
  pthread_mutex_lock(&j->grupo->trava);
  if (j->cancelado || j->grupo->cancelado) e = REDE_CANCELADO;
  else if (j->geracao != j->grupo->geracao) e = REDE_GERACAO;
  pthread_mutex_unlock(&j->grupo->trava);
  return e;
}
#ifndef __EMSCRIPTEN__
static uint64_t pedidoAgoraMs(void) {
  struct timespec t;
  if (clock_gettime(CLOCK_MONOTONIC, &t)) return 0;
  return (uint64_t)t.tv_sec * 1000u + (unsigned long)t.tv_nsec / 1000000u;
}
#endif
void rede_resposta_limpar(RedeResposta *r) {
  if (!r) return;
  free(r->corpo); free(r->cabecalhos); memset(r, 0, sizeof *r);
}

#if defined(NV_TPK40) && defined(__EMSCRIPTEN__)
#error "NV_TPK40 e so da libnuvio.so do Tizen 4/5; nunca junto com Emscripten"
#endif

#if defined(NV_TPK40) || defined(NV_UM_FIO)
// ST fibers also use pthread keys: compiler TLS belongs to the browser thread.
// PER-THREAD STATE WITHOUT _Thread_local (Tizen 4/5, #137/#180).
//
// The libnuvio.so of these TVs may be loaded through the host's own ELF loader
// (tizen-tpk/NuvioTpk40/Program40.cs), when the UEP refuses dlopen via memfd.
// That loader does not set up compiler TLS: a `_Thread_local` becomes a PT_TLS
// and R_ARM_TLS_DTPMOD32 relocations it does not know how to apply, and the
// first access (which is the first HTTPS request, on a new thread) brings the
// process down. It was the only compiler TLS in the whole lib (this module).
//
// Here the same state lives in a struct per thread, created on first use via a
// pthread_key (pegarHandle already uses the same technique) and freed by the key
// destructor when the thread dies. Each old name becomes a macro that is an
// lvalue, so the rest of the file does not change: `rede_teto = x`,
// `sizeof usoHost` and `&redeCancelLocal` stay valid. Outside NV_TPK40 (LG, Mac,
// tests, Tizen 6+) the code is the usual one, with _Thread_local.
#define REDE_HOSTS_POR_FIO 16
typedef struct { char h[96]; unsigned long ms; } UsoHost;
typedef struct {
  long limiteLocal;
  volatile int *cancelLocal;
  int limitouLocal;
  int cancelouLocal;
  long bytesLocal;
  int curlLocal;
  char *finalDst;
  unsigned finalTam;
  int parcialOk;
  UsoHost usoHost[REDE_HOSTS_POR_FIO];
  long teto;
  int restoRecusado;
  int lateral;
  char erroTxt[200];
  char erroBuf[256];
} RedeFio;
static pthread_key_t fioChave;
static pthread_once_t fioUma = PTHREAD_ONCE_INIT;
// If calloc fails (no memory), the thread uses this SHARED reserve instead of
// dereferencing NULL: it degrades the measurement of that request, it does not
// bring the app down.
static RedeFio fioReserva;
static void fioSoltar(void *p) { if (p != &fioReserva) free(p); }
static void fioCriarChave(void) { pthread_key_create(&fioChave, fioSoltar); }
static RedeFio *redeFio(void) {
  RedeFio *f;
  pthread_once(&fioUma, fioCriarChave);
  f = (RedeFio *)pthread_getspecific(fioChave);
  if (!f) {
    f = (RedeFio *)calloc(1, sizeof *f);
    if (!f) return &fioReserva;
    pthread_setspecific(fioChave, f);
  }
  return f;
}
long *rede_teto_ptr(void) { return &redeFio()->teto; }
#define redeLimiteLocal   (redeFio()->limiteLocal)
#define redeCancelLocal   (redeFio()->cancelLocal)
#define redeLimitouLocal  (redeFio()->limitouLocal)
#define redeCancelouLocal (redeFio()->cancelouLocal)
#define redeBytesLocal    (redeFio()->bytesLocal)
#define redeCurlLocal     (redeFio()->curlLocal)
#define redeFinalDst      (redeFio()->finalDst)
#define redeFinalTam      (redeFio()->finalTam)
#define redeParcialOk     (redeFio()->parcialOk)
#define usoHost           (redeFio()->usoHost)
#define redeRestoRecusado (redeFio()->restoRecusado)
#define redeLateral       (redeFio()->lateral)
#else
/* Local control of the current request. The state is never shared between
 * probes: each thread gets its own ceiling and cancel token. */
static _Thread_local long redeLimiteLocal;
static _Thread_local volatile int *redeCancelLocal;
static _Thread_local int redeLimitouLocal;
static _Thread_local int redeCancelouLocal;
static _Thread_local long redeBytesLocal;
// 1 = this thread is a side read to the video (rede_lateral, #385).
static _Thread_local int redeLateral;
#endif
static unsigned long redeAgoraMs(void);

static long redeLimiteAtual(void) {
  if (redeLimiteLocal > 0) return redeLimiteLocal;
  return rede_teto > 0 ? rede_teto : 0;
}

#ifdef __EMSCRIPTEN__
// ---------------------------------------------------------------- EMSCRIPTEN
// Network path for the Tizen target (WASM).
//
// WHY THE ONE BELOW CANNOT BE REUSED: the one below dlopens the device's libcurl.
// WebAssembly has no dlopen, and there is no libcurl to open. emcc compiles that
// code without complaint (dlfcn.h has stubs), and the only symptom is the login
// screen saying "no thread to talk to the server".
//
// Fetch exposes the final response URL and allows deadline/size aborts.
// The C API still waits: pthreads yield through Asyncify, fibers to fio1.
//
// CORS: IN A COMMON BROWSER THIS DOES NOT WORK AND IT IS NOT A DEFECT. The addon
// hosts, TMDB and Supabase do not send Access-Control-Allow-Origin for a file://
// origin. Inside the .wgt, Tizen waives the check for the addresses declared in
// <access origin="*"> in config.xml, which is why the JavaScript fork works on
// the TV. To test in desktop Chrome, the browser has to be started with
// --disable-web-security or through a proxy.
//
// Requests stop at their deadline, including while reading the response.

#include <emscripten.h>
#include <emscripten/threading.h>
#include "fio1.h"   // so tem corpo com NV_UM_FIO; nv_http troca de implementacao abaixo

// Makes the request and returns a malloc buffer with the body (with an extra NUL
// at the end, for whoever treats it as text). Writes the size to *tam and the
// HTTP status to *status. Returns 0 if the request did not even go out.
//
// `cabs` comes as a single string with one "Name: value" line per header,
// separated by \n, because passing an array of pointers through EM_JS would cost
// more code than joining and splitting.
//
// One bounded reader serves worker threads and cooperative fibers.
EM_JS(int, nv_http_iniciar_bruto, (const char *metodo, const char *url,
                                    const char *cabs, const char *corpo, int prazo,
                                    int teto, int modo), {
  if (!Module.nvFioReqs) { Module.nvFioReqs = {}; Module.nvFioProxId = 1; }
  var id = Module.nvFioProxId++;
  var cab = {};
  if (cabs) UTF8ToString(cabs).split("\n").forEach(function (linha) {
    var i = linha.indexOf(":");
    if (i > 0) cab[linha.slice(0, i).trim()] = linha.slice(i + 1).trim();
  });
  var controle = new AbortController();
  var reg = { pronto: false, erro: false, status: 0, url: "", etag: "", bytes: null,
              mime: "", tamanho: -1, retry: 0, limitado: false };
  Module.nvFioReqs[id] = reg;
  var terminar = function () {
    if (reg.pronto) return;
    reg.pronto = true;
    clearTimeout(timer);
  };
  var timer = setTimeout(function () {
    reg.erro = true; controle.abort(); terminar();
  }, prazo);
  var init = { method: UTF8ToString(metodo), headers: cab, redirect: "follow", signal: controle.signal };
  if (corpo) init.body = UTF8ToString(corpo);
  teto = teto > 0 ? teto : 33554432;
  fetch(UTF8ToString(url), init).then(async function (res) {
    reg.status = res.status;
    reg.url = res.headers.get("x-nuvio-url-final") || res.url || "";
    reg.etag = res.headers.get("etag") || "";
    reg.mime = (res.headers.get("content-type") || "").split(";")[0].trim().toLowerCase();
    var cl = res.headers.get("content-length");
    reg.tamanho = res.status === 200 && cl !== null && /^\\d+$/.test(cl.trim()) ? (Number(cl) <= 64 ? Number(cl) : -1) : -1;
    var raw = (res.headers.get("retry-after") || "").trim();
    if (/^[0-9]+$/.test(raw)) reg.retry = Math.min(2147483647, Number(raw));
    else if (/^(Mon|Tue|Wed|Thu|Fri|Sat|Sun)/i.test(raw)) {
      var until = Date.parse(raw);
      if (isFinite(until)) reg.retry = Math.min(2147483647, Math.max(0, Math.ceil((until - Date.now()) / 1000)));
    }
    if (modo === 1) { controle.abort(); reg.bytes = new Uint8Array(0); return; }
    if (!res.body) { reg.bytes = new Uint8Array(0); return; }
    // No arrayBuffer fallback: it would allocate an unbounded body.
    var reader = res.body.getReader(), parts = [], n = 0;
    while (!reg.pronto) {
      var part = await reader.read();
      if (part.done) break;
      var take = Math.min(part.value.length, teto - n);
        if (modo !== 2 && take) parts.push(part.value.slice(0, take));
      n += take;
      if (part.value.length > take || n === teto) {
        reg.limitado = true; controle.abort(); break;
      }
    }
    if (reg.pronto) return;
    reg.n = n;
    reg.retry = reg.retry || 0;
    reg.bytes = new Uint8Array(modo === 2 ? 0 : n);
    var offset = 0;
    parts.forEach(function (p) { reg.bytes.set(p, offset); offset += p.length; });
  }).catch(function (e) { if (!reg.pronto && e && e.name === 'AbortError') reg.erro = true; })
    .finally(terminar);
  return id;
});

static int nv_http_iniciar_assinc(const char *metodo, const char *url,
                                  const char *cabs, const char *corpo, int prazo,
                                  int teto, int modo) {
  return nv_http_iniciar_bruto(metodo, nv_media_url(url), cabs, corpo, prazo, teto, modo);
}

EM_JS(int, nv_http_pronto_assinc, (int id), {
  var reg = Module.nvFioReqs && Module.nvFioReqs[id];
  return reg && reg.pronto ? 1 : 0;
});

EM_JS(char *, nv_http_colher_bruto, (int id, int *tam, int *status,
                                      char *urlFinal, int urlFinalTam,
                                      char *etag, int etagTam, int *retryAfter,
                                      int *limitado, char *mime, int mimeTam,
                                      long *tamanho, int modo), {
  var reg = Module.nvFioReqs[id];
  delete Module.nvFioReqs[id];
  if (status) HEAP32[status >> 2] = 0;
  if (tam) HEAP32[tam >> 2] = 0;
  if (tamanho) HEAP32[tamanho >> 2] = reg && !reg.erro ? reg.tamanho : -1;
  if (retryAfter) HEAP32[retryAfter >> 2] = reg ? reg.retry : 0;
  if (!reg || reg.erro || !reg.bytes) return 0;
  if (status) HEAP32[status >> 2] = reg.status;
  // Probe URLs must fit in full: a truncated signed URL is unusable.
  if (modo === 1 && (reg.status < 200 || reg.status >= 300 ||
      !reg.url || lengthBytesUTF8(reg.url) >= urlFinalTam)) {
    if (urlFinal && urlFinalTam > 0) stringToUTF8("", urlFinal, urlFinalTam);
    return 0;
  }
  if (urlFinal && urlFinalTam > 0) stringToUTF8(reg.url, urlFinal, urlFinalTam);
  if (etag && etagTam > 0) stringToUTF8(reg.etag, etag, etagTam);
  if (mime && mimeTam > 0) stringToUTF8(reg.mime, mime, mimeTam);
  if (limitado) HEAP32[limitado >> 2] = reg.limitado ? 1 : 0;
  if (modo) { if (tam) HEAP32[tam >> 2] = reg.n || 0; return 1; }
  var n = reg.bytes.length, p = _malloc(n + 1);
  if (!p) return 0;
  HEAPU8.set(reg.bytes, p); HEAPU8[p + n] = 0;
  if (tam) HEAP32[tam >> 2] = n;
  return p;
});

EM_JS(int, nv_http_url_tamanho, (int id), {
  var reg = Module.nvFioReqs[id];
  return reg && reg.url ? lengthBytesUTF8(reg.url) + 1 : 1;
});
static char *nv_http_colher_assinc(int id, int *tam, int *status,
                                  char *urlFinal, int urlFinalTam,
                                  char *etag, int etagTam, int *retryAfter,
                                  int *limitado, char *mime, int mimeTam,
                                  long *tamanho, int modo) {
  int cap = urlFinal && urlFinalTam > 0 ? nv_http_url_tamanho(id) : 0;
  char *url = cap > urlFinalTam && cap <= (8 << 20) ? malloc((size_t)cap) : NULL;
  char *r = nv_http_colher_bruto(id, tam, status, url ? url : urlFinal,
                                url ? cap : urlFinalTam, etag, etagTam,
                                retryAfter, limitado, mime, mimeTam, tamanho, modo);
  if (r && ((cap > urlFinalTam && !url) ||
            (url && !nv_media_url_guardar(url, urlFinal, (size_t)urlFinalTam)))) {
    if (!modo) free(r);
    r = NULL; urlFinal[0] = 0;
  }
  free(url);
  return r;
}

// Call-site audit: app sondarRecusaFio, streams probes, diagnostico
// vazaoWorker and livetvdiag fioRede run in workers; descoberta also has
// synchronous fallbacks on thread-creation failure. Both contexts must yield
// to fetch callbacks. NV_UM_FIO uses its scheduler instead of nested Asyncify.
static void nv_http_esperar(int id) {
  while (!nv_http_pronto_assinc(id)) {
#ifdef NV_UM_FIO
    fio1_ceder();
#else
    emscripten_sleep(1);
#endif
  }
}

static char *nv_http(const char *metodo, const char *url, const char *cabs,
                     const char *corpo, int *tam, int *status,
                     char *urlFinal, int urlFinalTam,
                     char *etag, int etagTam, int *retryAfter, int prazo) {
  int limitado = 0, id;
  long limite = redeLimiteAtual();
  if (limite <= 0 || limite > REDE_CORPO_MAXIMO) limite = REDE_CORPO_MAXIMO;
  id = nv_http_iniciar_assinc(metodo, url, cabs, corpo, prazo, (int)limite, 0);
  // Worker event loops must run fetch callbacks while C waits.
  nv_http_esperar(id);
  char *r = nv_http_colher_assinc(id, tam, status, urlFinal, urlFinalTam,
                                 etag, etagTam, retryAfter, &limitado, NULL, 0, NULL, 0);
  if (limitado) redeLimitouLocal = 1;
  return r;
}

#ifndef NV_UM_FIO
_Thread_local long rede_teto = 0;
// Destination of the final address of the next request (only rede_baixar_trecho_st sets it).
static _Thread_local char *redeFinalDst;
static _Thread_local unsigned redeFinalTam;
#endif

void rede_preparar(void) { }   // there is no library to load
unsigned rede_pedido_capacidades(void) { return 0; }
// WGT: only public GET without redirects, streamed; never uses responseText.
EM_JS_DEPS(nv_fluxo_deps, "$wasmTable");
EM_ASYNC_JS(int, nv_http_fluxo, (const char *url, unsigned prazo, unsigned teto,
                                int callback, void *usuario, int *status, unsigned *total), {
  if (typeof ReadableStream === 'undefined' || typeof AbortController === 'undefined') return 2;
  var controle = new AbortController(), expirou = false, bloco = _malloc(16384);
  if (!bloco) return 3;
  var timer = setTimeout(function() { expirou = true; controle.abort(); }, prazo);
  try {
    var resposta = await fetch(UTF8ToString(url), {
      redirect: 'error', credentials: 'omit', signal: controle.signal
    });
    HEAP32[status >> 2] = resposta.status;
    if (!resposta.body || !resposta.body.getReader) return 2;
    var leitor = resposta.body.getReader(), n = 0;
    while (true) {
      var parte = await leitor.read();
      if (parte.done) break;
      if (parte.value.length > teto - n) return 8;
      n += parte.value.length; HEAPU32[total >> 2] = n;
      if (resposta.status >= 200 && resposta.status < 300) {
        for (var i = 0; i < parte.value.length; i += 16384) {
          var pedaco = parte.value.subarray(i, i + 16384);
          HEAPU8.set(pedaco, bloco);
          if (!wasmTable.get(callback)(bloco, pedaco.length, usuario)) return 4;
        }
      }
    }
    return 0;
  } catch (e) { return expirou ? 5 : 4; }
  finally { clearTimeout(timer); controle.abort(); _free(bloco); }
});
int rede_pedir(const RedePedido *p, RedeResposta *r) {
  if (!r) return 0;
  memset(r, 0, sizeof *r);
  // Os demais pedidos continuam indisponiveis: o XHR nao cumpre o contrato.
  if (p && p->receber_corpo && p->url && !strncmp(p->url,"https://",8) &&
      (!p->metodo || !strcmp(p->metodo,"GET")) && !p->seguir && !p->cabecalhos &&
      !p->corpo && !p->n_corpo && !p->job && !p->parar && !p->intervalo &&
      !p->janela_corpo_ms && !p->ca_arquivo && !p->tls_pessoal &&
      !p->max_cabecalhos && p->prazo_ms<=300000 && p->max_bytes<=REDE_CORPO_MAXIMO) {
    unsigned total=0;
    r->erro=nv_http_fluxo(p->url,p->prazo_ms?p->prazo_ms:15000,
        p->max_bytes?p->max_bytes:REDE_CORPO_PADRAO,
        (int)p->receber_corpo,p->corpo_usuario,&r->status,&total);
    r->n_corpo=total;
    return r->erro==REDE_OK;
  }
  r->erro = REDE_INDISPONIVEL;
  return 0; /* no XHR: do not promise a ceiling, timeout or cancel that does not exist */
}

// Joins the header array into a string with one line per header.
static char *juntarCabs(const char *const *cab, const char *extra) {
  size_t total = 1;
  int k;
  char *s;
  if (!cab && !extra) return NULL;
  for (k = 0; cab && cab[k]; k++) total += strlen(cab[k]) + 1;
  if (extra) total += strlen(extra) + 1;
  s = (char *)malloc(total);
  if (!s) return NULL;
  s[0] = 0;
  if (extra) { strcat(s, extra); strcat(s, "\n"); }
  for (k = 0; cab && cab[k]; k++) { strcat(s, cab[k]); strcat(s, "\n"); }
  return s;
}

// Single listener for the 401s: see rede_avisar_401 in the header.
static void (*aviso401)(const char *url);
void rede_avisar_401(void (*f)(const char *url)) { aviso401 = f; }
// Listener for network health: see rede_avisar_saude in the header.
static void (*avisoSaude)(int codigo, const char *url, unsigned primeiraMs);
void rede_avisar_saude(void (*f)(int codigo, const char *url, unsigned primeiraMs)) { avisoSaude = f; }
// Ouvinte do pedido por host (o painel de registro, aba Rede) — ver rede.h.
static void (*avisoHost)(const char *url, int codigo, int http, unsigned ms);
void rede_avisar_host(void (*f)(const char *url, int codigo, int http, unsigned ms)) { avisoHost = f; }

#ifdef NV_VIDAA
// EMPTY IS THE DEFAULT, as in every other file that uses NV_REC_URL (see
// recomenda.c, xtream.c, avisos.c, noticias.c, tex_cache.c): tools/env.sh only
// emits the -D when the recommendations service is configured, and a build
// without it must not fail to compile because of this.
#ifndef NV_REC_URL
#define NV_REC_URL ""
#endif
// /v1/proxy lives in the TV worker (servidor/tv), no longer in the API: there it
// does not disappear when someone publishes the API from another tree (issue #135).
#ifndef NV_VIDAA_PROXY_URL
#define NV_VIDAA_PROXY_URL "https://nuvio-tv.henriquef29.workers.dev"
#endif

// ---------------------------------------------------------------- VIDAA/PROXY
//
// The VIDAA TV page is served over https by the recommendations worker itself
// (rotaTv in servidor/recomendacoes/src/index.js). The Hisense Chromium blocks
// every http:// request made from inside it (mixed content), and some https
// requests also fail because the destination does not send CORS. Both cases
// reach here as the SAME symptom: nv_http returns NULL with http==0 (neither
// open() nor send() throws; the browser just refuses silently). The worker has a
// generic route for this, /v1/proxy (servidor/recomendacoes/src/proxy.js): it
// builds the same url as a query and returns it with CORS.
//
// NEVER PROXY:
//   - NV_REC_URL: that would ask the proxy to fetch itself.
//   - SUPABASE_URL: rotaProxy only accepts GET without an authentication header
//     (see proxy.js). Sending login there would only cost one extra round trip to
//     fail the same way, and the worst case would be logging the wrong url.
//   - VIDEO: the worker rejects video/audio content-types on purpose (see
//     tipoAceito in proxy.js). A HEAD/probe of a stream through it would always
//     return 415, never 200, so it would only waste the round. streams.c swaps
//     rede_url_final for rede_url_final_vidaa precisely so this distinction is not
//     needed here: that function NEVER tries the proxy (see below) and returns
//     "unknown" instead of "dead" when the block happens.
// The ACTIVE account server, not the build one: a self-hosted server (servidor.c) is
// chosen at runtime. Weak so the rede.c test builds without nuvem.c keep linking.
extern const char *nuvem_url(void) __attribute__((weak));
static int vidaaNuncaProxiar(const char *url) {
  if (NV_REC_URL[0] && !strncmp(url, NV_REC_URL, strlen(NV_REC_URL))) return 1;
  if (!strncmp(url, NV_VIDAA_PROXY_URL, strlen(NV_VIDAA_PROXY_URL))) return 1;
  if (nuvem_url) {
    const char *conta = nuvem_url();
    if (conta && conta[0] && !strncmp(url, conta, strlen(conta))) return 1;
  }
#ifdef NV_SUPABASE_URL
  if (NV_SUPABASE_URL[0] && !strncmp(url, NV_SUPABASE_URL, strlen(NV_SUPABASE_URL))) return 1;
#endif
  return 0;
}

// A URL THAT "LOOKS LIKE VIDEO", by the same signals the Xtream panel classifier
// uses on the worker side (xtream.js: classificar), i.e. a streaming path or a
// media extension. It does not need to be exhaustive: the goal here is only to
// avoid sending the proxy something that IT will reject by type, never to decide
// what is or is not video for playback (that belongs to the addon).
static int vidaaPareceVideo(const char *url) {
  static const char *caminhos[] = { "/live/", "/movie/", "/series/", "/timeshift/", "/hls/", "/streaming/" };
  static const char *extensoes[] = { ".m3u8", ".m3u", ".ts", ".mp4", ".mkv", ".avi" };
  size_t i;
  for (i = 0; i < sizeof caminhos / sizeof caminhos[0]; i++)
    if (strstr(url, caminhos[i])) return 1;
  for (i = 0; i < sizeof extensoes / sizeof extensoes[0]; i++) {
    const char *p = strstr(url, extensoes[i]);
    // Only counts near the end (before `?`/`#` or the end of the string): a ".mp4"
    // in the MIDDLE of a CDN path is not the resource's extension.
    if (p) { const char *f = p + strlen(extensoes[i]);
      if (*f == 0 || *f == '?' || *f == '#') return 1; }
  }
  return 0;
}

// Host[:port] of an http(s) URL, for the table below and for the log. Strings
// only: the Emscripten branch never has libcurl to do this through an API.
static void vidaaHostDe(const char *url, char *dst, size_t tam) {
  const char *p = strstr(url, "://"), *fim;
  size_t n;
  dst[0] = 0;
  if (!p) return;
  p += 3;
  for (fim = p; *fim && *fim != '/' && *fim != '?' && *fim != '#'; fim++) {}
  n = (size_t)(fim - p);
  if (n >= tam) n = tam - 1;
  memcpy(dst, p, n);
  dst[n] = 0;
}

// HOSTS ALREADY PROVEN REACHABLE ONLY VIA THE PROXY, so the NEXT calls to the same
// host do not pay the lost round again (direct https until status 0, and only then
// the proxy). 64 is a generous ceiling: one title does not talk to more than a dozen
// distinct addons/CDNs. Eviction is by oldest index (round-robin), not a true LRU:
// simple and sufficient for a table of this size, which exists only to SAVE a round,
// never to decide correctness (the worst case of a wrong eviction is paying the lost
// round again, not an improper proxy use).
#define VIDAA_HOSTS_MAX 64
static char vidaaHosts[VIDAA_HOSTS_MAX][128];
static int vidaaHostsN;
static int vidaaHostsProx;
static pthread_mutex_t vidaaHostsTrava = PTHREAD_MUTEX_INITIALIZER;

static int vidaaHostViaProxy(const char *host) {
  int i, achou = 0;
  if (!host[0]) return 0;
  pthread_mutex_lock(&vidaaHostsTrava);
  for (i = 0; i < vidaaHostsN; i++)
    if (!strcmp(vidaaHosts[i], host)) { achou = 1; break; }
  pthread_mutex_unlock(&vidaaHostsTrava);
  return achou;
}

// Records the host and logs ONCE: the absence from the table is itself the guard:
// whoever is already there does not enter again, nor log again.
static void vidaaHostLembrar(const char *host) {
  int i, ja = 0;
  if (!host[0]) return;
  pthread_mutex_lock(&vidaaHostsTrava);
  for (i = 0; i < vidaaHostsN; i++)
    if (!strcmp(vidaaHosts[i], host)) { ja = 1; break; }
  if (!ja) {
    int slot;
    if (vidaaHostsN < VIDAA_HOSTS_MAX) slot = vidaaHostsN++;
    else { slot = vidaaHostsProx; vidaaHostsProx = (vidaaHostsProx + 1) % VIDAA_HOSTS_MAX; }
    snprintf(vidaaHosts[slot], sizeof vidaaHosts[slot], "%s", host);
  }
  pthread_mutex_unlock(&vidaaHostsTrava);
  if (!ja) printf("[rede] via proxy: %s\n", host);
}

// Minimal percent-encoding (RFC 3986, only the "unreserved" characters are left out):
// enough for a whole url to fit inside ?u=. malloc: the caller frees it.
static char *vidaaUrlEncode(const char *s) {
  static const char hex[] = "0123456789ABCDEF";
  size_t n = strlen(s), i, o = 0;
  char *out = (char *)malloc(n * 3 + 1);
  if (!out) return NULL;
  for (i = 0; i < n; i++) {
    unsigned char c = (unsigned char)s[i];
    if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') out[o++] = (char)c;
    else { out[o++] = '%'; out[o++] = hex[c >> 4]; out[o++] = hex[c & 0xF]; }
  }
  out[o] = 0;
  return out;
}

// "NV_VIDAA_PROXY_URL/v1/proxy?u=<url-encoded>", num buffer malloc'ado (o chamador
// libera). NULL so por falta de memoria.
static char *vidaaUrlProxy(const char *url) {
  char *enc = vidaaUrlEncode(url), *out;
  size_t tam;
  if (!enc) return NULL;
  tam = strlen(NV_VIDAA_PROXY_URL) + strlen("/v1/proxy?u=") + strlen(enc) + 1;
  out = (char *)malloc(tam);
  if (out) snprintf(out, tam, "%s/v1/proxy?u=%s", NV_VIDAA_PROXY_URL, enc);
  free(enc);
  return out;
}
#endif /* NV_VIDAA */

#ifdef NV_VIDAA
// Is an AUTHORIZATION header present (in `cab` or in the fixed `extraCab` of the
// caller)? If so, this call NEVER goes to the generic /v1/proxy, neither forced
// (http://) nor by retry (https:// with status 0): rotaProxy only forwards `accept`
// and `if-none-match` (see proxy.js) and DISCARDS any other header, so proxying an
// authenticated request would return a 401 for LACK of credential, not because the
// credential is invalid, and rede_avisar_401 cannot tell the two apart.
// NV_REC_URL/Supabase already leave through the list of forbidden destinations; this
// covers Trakt and any other https host that needs Authorization.
static int vidaaTemAutorizacao(const char *const *cab, const char *extraCab) {
  int k;
  if (extraCab && !strncasecmp(extraCab, "Authorization:", 14)) return 1;
  for (k = 0; cab && cab[k]; k++)
    if (!strncasecmp(cab[k], "Authorization:", 14)) return 1;
  return 0;
}

static int vidaaPodeProxiar(const char *url, const char *const *cab, const char *extraCab) {
  return !vidaaNuncaProxiar(url) && !vidaaPareceVideo(url) &&
         !vidaaTemAutorizacao(cab, extraCab);
}
#endif

static int nvPrazo(int segundos) {
  return segundos > 0 ? (segundos > INT_MAX / 1000 ? INT_MAX : segundos * 1000) : 15000;
}

static char *pedir2(const char *metodo, const char *url, int segundos, const char *const *cab,
                    const char *extraCab, const char *corpo,
                    long *tam, int *status, char *etag, unsigned tamEtag,
                    int *retryAfter) {
  char *cabs, *corpoResp;
  int n = 0, http = 0;
#ifdef NV_VIDAA
  unsigned long inicioPedido = redeAgoraMs();
  char *urlProxiada = NULL;
  const char *urlEfetiva = url;
#endif
  if (etag && tamEtag) etag[0] = 0;
  if (status) *status = 0;
  if (retryAfter) *retryAfter = 0;
  if (!url || !*url) return NULL;
  if (!status && (!metodo || !strcmp(metodo, "GET")) && negcache_barra(url, (long)time(NULL))) return NULL;
#ifdef NV_VIDAA
  // http:// NEVER GOES DIRECTLY: the TV page is https, and the browser blocks mixed
  // content before even trying the connection. A HOST ALREADY KNOWN as "reachable only
  // via proxy" (vidaaHostLembrar, further below) also goes directly by the same route,
  // so as not to pay the lost round again.
  if (vidaaPodeProxiar(url, cab, extraCab)) {
    if (!strncmp(url, "http://", 7)) {
      urlProxiada = vidaaUrlProxy(url);
      if (urlProxiada) urlEfetiva = urlProxiada;
    } else {
      char host[128];
      vidaaHostDe(url, host, sizeof host);
      if (vidaaHostViaProxy(host)) {
        urlProxiada = vidaaUrlProxy(url);
        if (urlProxiada) urlEfetiva = urlProxiada;
      }
    }
  }
  cabs = juntarCabs(cab, extraCab);
  corpoResp = nv_http(metodo, urlEfetiva, cabs, corpo, &n, &http,
                      redeFinalDst, (int)redeFinalTam, etag, (int)tamEtag, retryAfter, nvPrazo(segundos));
  free(cabs);
  // HTTPS THAT FAILED DIRECTLY (http==0: it did not even get a status, the same symptom
  // as the mixed-content block) -> tries 1x via the proxy. Only when it HAD NOT already
  // gone through it: the http:// case and the known host above already used the right
  // route from the start, and retrying would only repeat the same failure.
  if (!corpoResp && http == 0 && !urlProxiada && vidaaPodeProxiar(url, cab, extraCab)) {
    char *urlP = vidaaUrlProxy(url);
    if (urlP) {
      char *cabs2 = juntarCabs(cab, extraCab);
      int n2 = 0, http2 = 0;
      char fim2[512];
      char *r2;
      fim2[0] = 0;
      unsigned long gastoPedido = redeAgoraMs() - inicioPedido;
      int resta = nvPrazo(segundos) - (int)gastoPedido;
      r2 = resta > 0 ? nv_http(metodo, urlP, cabs2, corpo, &n2, &http2, fim2, (int)sizeof fim2, etag, (int)tamEtag, NULL, resta) : NULL;
      free(cabs2);
      // ONLY VALID IF THE PROXY IS WHAT FETCHED. rotaProxy sends x-nuvio-url-final (the real
      // destination, "http...") in EVERY response that came from the destination, 404
      // included; without the header, nv_http returns the address of the worker itself, and
      // the response is its own: a proxy error (403/415/429/502/504) or a nonexistent route.
      // MEASURED on 24/09: the published worker did not yet have /v1/proxy and answered
      // 401 {"erro":"nao autenticado"} to any url. This branch accepted that 401 as if it
      // came from the destination: it logged "via proxy: images.metahub.space" (the proxy
      // had fetched nothing), noted the host, and from then on every request to it went
      // only to the proxy, without trying the direct route: 22 to 99 "HTTP 401 on
      // images.metahub.space" per home opening. A host that failed ONCE by chance (network)
      // stayed stuck on the broken proxy in the same way. Now it only notes when the proxy
      // delivered, and the worker's error comes out with the right name in the log.
      if (r2 && !strncmp(fim2, "http", 4) &&
          !(NV_REC_URL[0] && !strncmp(fim2, NV_REC_URL, strlen(NV_REC_URL))) &&
          strncmp(fim2, NV_VIDAA_PROXY_URL, strlen(NV_VIDAA_PROXY_URL))) {
        char host[128];
        corpoResp = r2; n = n2; http = http2;
        vidaaHostDe(url, host, sizeof host);
        vidaaHostLembrar(host);
      } else if (r2) {
        char host[128];
        vidaaHostDe(url, host, sizeof host);
        printf("[rede] proxy nao buscou %s (HTTP %d do worker)\n", host, http2);
        free(r2);
      }
      free(urlP);
    }
  }
  free(urlProxiada);
#else
  cabs = juntarCabs(cab, extraCab);
  corpoResp = nv_http(metodo, url, cabs, corpo, &n, &http,
                      redeFinalDst, (int)redeFinalTam, etag, (int)tamEtag, retryAfter, nvPrazo(segundos));
  free(cabs);
#endif
  if (status) *status = http;
  // XHR without status and without body = there was no response (network, DNS, CORS):
  // this is the network health signal and the "6" of curl. Any status is a transport
  // that worked.
  if (avisoSaude) avisoSaude(corpoResp || http ? 0 : 6, url, 0);
  if (avisoHost) avisoHost(url, corpoResp || http ? 0 : 6, http, 0);
  if (http == 401 && aviso401) aviso401(url);
  negcache_nota(url, corpoResp || http ? 0 : 6, http, (long)time(NULL));
  if (!corpoResp) { char seg[120];
    printf("[rede] falhou em %s\n", rede_url_publica(url, seg, sizeof seg));
    return NULL; }

  if (redeCancelLocal && *redeCancelLocal) {
    redeCancelouLocal = 1;
    free(corpoResp);
    return NULL;
  }

  // CEILING: here it only CUTS, it does not interrupt.
  //
  // In libcurl the ceiling aborted the connection from inside the receiver, so a server
  // that ignores the Range stopped sending. A synchronous XHR has no such cut point:
  // when the call returns, the WHOLE body has already arrived. A server that ignores
  // the Range on a 20 GB file would download the 20 GB before this line runs. It is
  // recorded as a real limitation of this target, not as a detail: if rede_baixar_trecho
  // starts to freeze the app, this is the reason.
  if (rede_teto > 0 && (long)n > rede_teto) {
    n = (int)rede_teto;
    corpoResp[n] = 0;
  }
  if (redeLimiteAtual() > 0 && (long)n > redeLimiteAtual()) {
    n = (int)redeLimiteAtual();
    corpoResp[n] = 0;
    redeLimitouLocal = 1;
  }
  redeBytesLocal = n;

  // Same rule as the libcurl path: 4xx becomes NULL for callers that did NOT ask for the
  // status, and the body is returned for those who asked. The body of a PostgREST error
  // is the only clue as to which function or table is missing.
  if (http >= 400 && !status) {
    free(corpoResp);
    { char seg[120];
      printf("[rede] HTTP %d em %s\n", http, rede_url_publica(url, seg, sizeof seg)); }
    fflush(stdout);
    return NULL;
  }
  if (tam) *tam = n;
  return corpoResp;
}

static char *pedir(const char *metodo, const char *url, int segundos, const char *const *cab,
                   const char *extraCab, const char *corpo,
                   long *tam, int *status) {
  return pedir2(metodo, url, segundos, cab, extraCab, corpo, tam, status, NULL, 0, NULL);
}

char *rede_baixar_etag(const char *url, int segundos, const char *const *cab,
                       int *status, char *etag, unsigned tamEtag) {
  return pedir2("GET", url, segundos, cab, NULL, NULL, NULL, status, etag, tamEtag, NULL);
}

char *rede_baixar(const char *url, int segundos) {
  return pedir("GET", url, segundos, NULL, NULL, NULL, NULL, NULL);
}

char *rede_baixar_bin(const char *url, int segundos, long *tam) {
  return pedir("GET", url, segundos, NULL, NULL, NULL, tam, NULL);
}

char *rede_baixar_com(const char *url, int segundos, const char *const *cab) {
  return pedir("GET", url, segundos, cab, NULL, NULL, NULL, NULL);
}

// Streamed GET in the .wgt: the synchronous XHR only delivers the whole body, so the
// "stream" here is the body downloaded at once, delivered in 64 KB pieces. The byte
// ceiling applies in the same way (the WASM heap is the limit).
int rede_baixar_fluxo(const char *url, int segundos, const char *const *cab,
                      int (*cb)(const char *dados, size_t n, void *u), void *u,
                      long long maxBytes, int *status, long long *bytes) {
  long tam = 0, i;
  char *b;
  if (bytes) *bytes = 0;
  if (status) *status = 0;
  if (!cb) return 0;
  b = pedir("GET", url, segundos, cab, NULL, NULL, &tam, status);
  if (!b) return 0;
  if (maxBytes > 0 && tam > maxBytes) { free(b); return 0; }
  if (bytes) *bytes = tam;
  for (i = 0; i < tam; i += 65536)
    if (!cb(b + i, (size_t)(tam - i < 65536 ? tam - i : 65536), u)) break;
  free(b);
  return status ? (*status >= 200 && *status < 300) : 1;
}

// See rede.h. No `status` for pedir2, which then already returns NULL for >= 400 and
// logs only the host (rede_url_publica): the panel url goes in the body and never
// passes through here in a log.
char *rede_postar_bin(const char *url, int segundos, const char *corpo, long *tam) {
  return pedir("POST", url, segundos, NULL, "Content-Type: text/plain", corpo ? corpo : "", tam, NULL);
}

char *rede_baixar_st(const char *url, int segundos, const char *const *cab,
                     int *status) {
  return pedir("GET", url, segundos, cab, NULL, NULL, NULL, status);
}
char *rede_baixar_st_retry(const char *url, int segundos, const char *const *cab,
                           int *status, int *retryAfter) {
  return pedir2("GET", url, segundos, cab, NULL, NULL, NULL, status, NULL, 0, retryAfter);
}

// ONE Range request (the chunked loop is rede_baixar_trecho_st, at the end of the file).
// XHR does not deliver a cut body: a connection that closes before the Content-Length is
// a network error and the body disappears. Here there is never a "partial".
static char *trechoUmaVez(const char *url, int segundos, long long ini, long long fim,
                          long *tam, int *status, int *erro,
                          char *final, unsigned tamFinal) {
  char faixa[80];
  const char *cab[2];
  char *r;
  int st = 0;
  if (erro) *erro = 0;
  if (final && tamFinal) final[0] = 0;
  snprintf(faixa, sizeof faixa, "Range: bytes=%lld-%lld", ini, fim);
  cab[0] = faixa; cab[1] = NULL;
  rede_teto = (long)(fim - ini + 1);
  redeFinalDst = final; redeFinalTam = final ? tamFinal : 0;
  r = pedir("GET", url, segundos, cab, NULL, NULL, tam, &st);
  redeFinalDst = NULL; redeFinalTam = 0;
  rede_teto = 0;
  if (status) *status = st;
  // With `status` the pedir returns the error body; here the body is only valid on 2xx.
  if (r && (st < 200 || st >= 300)) {
    char seg[120];
    printf("[rede] HTTP %d em %s\n", st, rede_url_publica(url, seg, sizeof seg));
    fflush(stdout);
    free(r); r = NULL;
    if (tam) *tam = 0;
  }
  return r;
}

char *rede_postar(const char *url, int segundos, const char *const *cab,
                  const char *corpo) {
  return rede_postar_st(url, segundos, cab, corpo, NULL);
}

// DELETE is a real verb here, not a POST with an empty body: Trakt removes an item from
// the resume bar via DELETE /sync/playback/:id, and answers a POST to the same URL with
// 404. See trakt_playback_remover.
char *rede_apagar(const char *url, int segundos, const char *const *cab,
                  int *status) {
  char *r;
  r = pedir("DELETE", url, segundos, cab, NULL, NULL, NULL, status);
  // 204 with no body is the NORMAL response to an accepted DELETE. Returning NULL there would
  // make the caller read success as a transport failure.
  if (!r && status && *status > 0) return strdup("");
  return r;
}

char *rede_postar_st(const char *url, int segundos, const char *const *cab,
                     const char *corpo, int *status) {
  return rede_postar_st_retry(url, segundos, cab, corpo, status, NULL);
}

char *rede_postar_st_retry(const char *url, int segundos, const char *const *cab,
                           const char *corpo, int *status, int *retryAfter) {
  int temCt = 0, k;
  char *r;
  // JSON is the default (Supabase, Trakt); whoever sends their own Content-Type
  // (Real-Debrid wants form-urlencoded) does not get a second one.
  for (k = 0; cab && cab[k]; k++)
    if (!strncasecmp(cab[k], "Content-Type:", 13)) temCt = 1;
  r = pedir2("POST", url, segundos, cab, temCt ? NULL : "Content-Type: application/json",
             corpo ? corpo : "", NULL, status, NULL, 0, retryAfter);
  // TRANSPORT failure still returns NULL; the body of a 4xx is returned. A POST that
  // answered with an empty body returns "" and not NULL, as in the other path.
  if (!r && status && *status > 0) return strdup("");
  return r;
}

// Account row updates use the same WGT bridge as authenticated POST/DELETE.
char *rede_patch_st(const char *url, int segundos, const char *const *cab,
                    const char *corpo, int *status) {
  char *r = pedir("PATCH", url, segundos, cab, NULL, corpo, NULL, status);
  if (!r && status && *status > 0) return strdup("");
  return r;
}

// PUT of JSON through the same bridge (TorBox edits an item only via PUT).
char *rede_colocar_st(const char *url, int segundos, const char *const *cab,
                      const char *corpo, int *status) {
  char *r = pedir2("PUT", url, segundos, cab, "Content-Type: application/json",
                   corpo ? corpo : "", NULL, status, NULL, 0, NULL);
  if (!r && status && *status > 0) return strdup("");
  return r;
}

void rede_discord_ca(const char *caminho) { (void)caminho; }
const char *rede_ultimo_erro(void) { return ""; }

char *rede_postar_seguro_st(const char *url, int segundos, const char *const *cab,
                            const char *corpo, int *status) {
  if (status) *status = 0;
  if (!url || strncmp(url, "https://", 8)) return NULL;
  return rede_postar_st(url, segundos, cab, corpo, status);
}

#ifdef NV_VIDAA
// HEAD never downloads a media body, including when Range would be ignored;
// in --um-fio nv_http is fetch() and yields to the other fibers meanwhile.
// 1 resolved, 0 dead (real HTTP error), -1 unknown (blocked, or HEAD refused:
// signed GET URLs answer HEAD with 403).
static int sondaVidaa(const char *url, int segundos, const char *cabs, char *dst, unsigned tam, int *http) {
  int n = 0;
  char *corpo;
  *http = 0;
  dst[0] = 0;
  corpo = nv_http("HEAD", url, cabs, NULL, &n, http, dst, (int)tam, NULL, 0, NULL, nvPrazo(segundos));
  if (!corpo) return -1;
  free(corpo);
  if (*http == 403 || *http == 405 || *http == 501) return -1;
  if (*http >= 200 && *http < 300 && dst[0]) return 1;
  return *http > 0 ? 0 : -1;
}
#else
// Probe headers only: abort before downloading media, even if Range is ignored.
static int nv_url_sonda(const char *url, const char *cabs, char *dst,
                         int tam, int *status, char *mime, int mimeTam, long *corpo, int prazo) {
  int id;
  char *headers = cabs && *cabs ? NULL : strdup("Range: bytes=0-63");
  if (cabs && *cabs) {
    headers = malloc(strlen(cabs) + 22);
    if (headers) sprintf(headers, "%s\nRange: bytes=0-63", cabs);
  }
  if (!headers) return 0;
  id = nv_http_iniciar_assinc("GET", url, headers, NULL, prazo, 64, 1);
  free(headers);
  nv_http_esperar(id);
  char *ok = nv_http_colher_assinc(id, NULL, status, dst, tam, NULL, 0, NULL,
                                  NULL, mime, mimeTam, corpo, 1);
  return ok && *status >= 200 && *status < 300 && dst[0];
}
#endif

int rede_url_final_cab(const char *url, int segundos, const char *const *cab,
                       char *dst, unsigned tam, int *status) {
  return rede_url_final_tipo(url, segundos, cab, dst, tam, status, NULL, 0, NULL);
}

int rede_url_final_tipo(const char *url, int segundos, const char *const *cab,
                        char *dst, unsigned tam, int *status,
                        char *mime, unsigned mimeTam, long *corpo) {
  char *cabs;
  int ok, http = 0;
  long c32 = -1;
  if (status) *status = 0;
  if (mime && mimeTam) mime[0] = 0;
  if (corpo) *corpo = -1;
  if (dst && tam) dst[0] = 0;
  if (!url || !*url || !dst || !tam || tam > INT_MAX) return 0;
  // A tiny piece instead of HEAD, for the same reason as the other path: debrid servers
  // answer HEAD with 405 or lie in the redirect, but they honor Range.
  cabs = juntarCabs(cab, NULL);
  if (cab && cab[0] && !cabs) return 0;
#ifdef NV_VIDAA
  // No type/size from HEAD (mime empty, corpo -1). Unknown is not dead: the
  // player tries the URL itself (same policy as verificarUma).
  ok = sondaVidaa(url, segundos, cabs, dst, tam, &http);
  if (ok < 0) ok = snprintf(dst, tam, "%s", url) < (int)tam;
#else
  ok = nv_url_sonda(url, cabs, dst, (int)tam, &http, mime,
                    mime && mimeTam < INT_MAX ? (int)mimeTam : 0, &c32, nvPrazo(segundos));
#endif
  free(cabs);
  if (corpo) *corpo = c32;
  if (status) *status = http;
  return ok;
}

int rede_url_final(const char *url, int segundos, char *dst, unsigned tam) {
  return rede_url_final_cab(url, segundos, NULL, dst, tam, NULL);
}

#ifdef NV_VIDAA
// See rede.h. NEVER goes through the proxy (pedir2 itself avoids this via
// vidaaPareceVideo: a video url always comes back as 415 from the worker), so this call
// is ALWAYS direct: a mixed-content or CORS block here is ROUTINE, not the exception, and
// it is exactly what -1 communicates to the caller.
int rede_url_final_vidaa(const char *url, int segundos, char *dst, unsigned tam) {
  int http;
  if (!url || !*url || !dst || tam == 0) return -1;
  return sondaVidaa(url, segundos, NULL, dst, tam, &http);
}
#endif

// Tizen throughput uses timed Range chunks, starting at 1 MB and doubling
// below 0.7 s up to 8 MB. Fetch discards the body in JavaScript and aborts
// at the chunk limit or remaining deadline. Even when Range is ignored,
// bytes/kbps describe only bytes consumed before abort, never the file size.
// Each chunk contributes at least one sample, repeated per elapsed second.
static int nv_http_contar(const char *url, const char *cabs, double ini,
                            double fim, int *status, char *urlFinal,
                            int urlFinalTam, int prazo) {
  int id, n = 0;
  char *headers = malloc((cabs ? strlen(cabs) : 0) + 96);
  if (!headers) return -1;
  sprintf(headers, "%s%sRange: bytes=%.0f-%.0f", cabs ? cabs : "", cabs && *cabs ? "\n" : "", ini, fim);
  id = nv_http_iniciar_assinc("GET", url, headers, NULL, prazo, (int)(fim - ini + 1), 2);
  free(headers);
  nv_http_esperar(id);
  return nv_http_colher_assinc(id, &n, status, urlFinal, urlFinalTam, NULL, 0, NULL,
                              NULL, NULL, 0, NULL, 2) ? n : -1;
}

void rede_vazao_espera(unsigned long ms) { (void)ms; }

int rede_medir_vazao(const char *url, const char *const *cab, int segundos,
                     long inicio, long long maxBytes, volatile int *cancelado,
                     int *kbps, int nMax, RedeVazao *res,
                     char *final, unsigned tamFinal) {
  char *cabs;
  char atual[NV_MEDIA_URL_MAX];
  unsigned long t0, janela, gasto = 0;
  long long pos = inicio > 0 ? inicio : 0, total = 0, pedaco = 1024LL * 1024LL;
  int nSeg = 0, primeiro = 1;
  if (res) memset(res, 0, sizeof *res);
  if (final && tamFinal) final[0] = 0;
  if (!url || !*url) { if (res) res->erro = 2; return 0; }
  if (segundos < 1) segundos = 1;
  janela = (unsigned long)segundos * 1000UL;
  snprintf(atual, sizeof atual, "%s", url);
  cabs = juntarCabs(cab, NULL);
  t0 = redeAgoraMs();
  while (gasto < janela && (maxBytes <= 0 || total < maxBytes)) {
    unsigned long a = redeAgoraMs(), dt;
    int st = 0, n, k, reps;
    char fin[NV_MEDIA_URL_MAX];
    if (cancelado && *cancelado) { if (res) res->cancelado = 1; break; }
    fin[0] = 0;
    n = nv_http_contar(atual, cabs, (double)pos, (double)(pos + pedaco - 1), &st,
                       fin, (int)sizeof fin, (int)(janela - gasto));
    dt = redeAgoraMs() - a;
    if (res) res->status = st;
    if (primeiro && final && tamFinal) snprintf(final, tamFinal, "%s", fin);
    if (n < 0 || st == 0) { if (res) res->erro = -1; break; }
    if (st < 200 || st >= 300 || n == 0) break;
    if (primeiro && res) res->esperaMs = dt;
    primeiro = 0;
    // The following pieces go directly to the final address: without paying the addon's
    // redirect again for each piece.
    if (fin[0]) snprintf(atual, sizeof atual, "%s", fin);
    total += n;
    pos += n;
    gasto = redeAgoraMs() - t0;
    reps = (int)(dt / 1000UL);
    if (reps < 1) reps = 1;
    for (k = 0; k < reps && kbps && nSeg < nMax; k++)
      kbps[nSeg++] = (int)((long long)n * 8 / (long long)(dt > 0 ? dt : 1));
    if (st == 200) break;              // Range ignored: bounded sample only
    if ((long long)n < pedaco) break;  // o arquivo acabou
    if (dt < 700UL && pedaco < 8LL * 1024LL * 1024LL) pedaco *= 2;
  }
  free(cabs);
  if (res) {
    res->bytes = total;
    res->ms = gasto;
    if (cancelado && *cancelado) res->cancelado = 1;
  }
  if (res && res->cancelado) return 0;
  return nSeg;
}

// Warming a connection: the browser manages its own, there is nothing to open from here.
int rede_aquecer_lote(const char *const *origens, int n, unsigned *ms) {
  (void)origens; (void)n; (void)ms;
  return 0;
}

int rede_aquecer_job(const char *const *origens, int n, unsigned *ms, RedeJob *job) {
  (void)job; return rede_aquecer_lote(origens, n, ms);
}

// The browser does not open a socket. The Tizen web websocket uses the browser's own
// WebSocket (discordws.c); these exist so the module links.
RedeTls *rede_tls_abrir(const char *url, int segundos) { (void)url; (void)segundos; return NULL; }
int rede_tls_enviar(RedeTls *t, const void *buf, size_t n) { (void)t; (void)buf; (void)n; return -1; }
int rede_tls_tentar_enviar(RedeTls *t, const void *buf, size_t n, size_t *foi) { (void)t; (void)buf; (void)n; if (foi) *foi = 0; return -1; }
int rede_tls_receber(RedeTls *t, void *buf, size_t n, int esperaMs) { (void)t; (void)buf; (void)n; (void)esperaMs; return -1; }
void rede_tls_fechar(RedeTls *t) { (void)t; }

#else

#ifndef NV_TPK40   // on NV_TPK40 these names are macros of the per-thread struct (top of file)
// libcurl code of the last request of THIS thread (0 = transport ok). Only
// rede_baixar_trecho_st reads it: the rest of the module keeps returning NULL and logging.
static _Thread_local int redeCurlLocal;
#endif
// Numeric transport error for this thread. Raw backend errors may contain
// request URLs/credentials, so never publish them in the UI or log (#418).
#ifdef NV_TPK40
// 4/5: sem TLS de compilador (ver o RedeFio la em cima).
#define redeErroTxt (redeFio()->erroTxt)
#define redeErroBuf (redeFio()->erroBuf)
#else
static _Thread_local char redeErroTxt[200];
static _Thread_local char redeErroBuf[256];   // CURLOPT_ERRORBUFFER (>= 256 bytes)
#endif
// CA bundle (Mozilla, art/discord-ca.pem) configured once at startup. Android's
// libcurl+mbedTLS is built with no CA path at all.
static char discordCa[600];
#ifndef NV_TPK40
// Destination of the final address of the next request (only rede_baixar_trecho_st sets it).
static _Thread_local char *redeFinalDst;
static _Thread_local unsigned redeFinalTam;
// 1 = the current request accepts a CUT body (a 206 that closed before the end): only
// trechoUmaVez sets it. See the note there.
static _Thread_local int redeParcialOk;
#endif

// libcurl constants written by hand: there is no curl.h in the device SDK, and pulling the
// whole header for half a dozen numbers is not worth it. The values have been stable forever
// (CURLOPTTYPE_OBJECTPOINT = 10000 etc).
#define OPT_URL             10002
#define OPT_WRITEFUNCTION   20011
#define OPT_WRITEDATA       10001
#define OPT_TIMEOUT            13
#define OPT_FOLLOWLOCATION     52
#define OPT_SSL_VERIFYPEER     64
#define OPT_SSL_VERIFYHOST     81
#define OPT_USERAGENT       10018
#define OPT_ACCEPT_ENCODING 10102
#define OPT_NOSIGNAL          99
#define OPT_HTTPHEADER      10023
#define OPT_NOBODY             44
#define OPT_RANGE           10007
#define INFO_URL_FINAL    1048577
#define OPT_POSTFIELDS      10015
#define OPT_POST               47
// CURLOPT_CUSTOMREQUEST. Numeric like the others: this layer opens libcurl via dlopen and
// never includes curl.h, so the constants are transcribed.
#define OPT_CUSTOMREQUEST   10036
// CURLINFO_RESPONSE_CODE = CURLINFO_LONG (0x200000) + 2.
#define INFO_RESPONSE_CODE   2097154
// CURLINFO_TOTAL_TIME = CURLINFO_DOUBLE (0x300000) + 3: segundos do pedido.
#define INFO_TEMPO_TOTAL     3145731
// CURLINFO_NAMELOOKUP/CONNECT/APPCONNECT_TIME = CURLINFO_DOUBLE + 4/5/33.
#define INFO_TEMPO_DNS       3145732
#define INFO_TEMPO_TCP       3145733
#define INFO_TEMPO_TLS       3145761
// Cabecalhos de RESPOSTA. So rede_baixar_etag os pede; ver a nota la.
#define OPT_HEADERFUNCTION  20079
#define OPT_HEADERDATA      10029
// CURLOPT_MAXCONNECTS: size of the handle's connection cache. See pegarHandle.
#define OPT_MAXCONNECTS        71
// Timeouts in milliseconds (7.16.2+), so the second attempt fits in what is left of the
// request's deadline. See rede_baixar_interno2.
#define OPT_TIMEOUT_MS        155
#define OPT_CONNECTTIMEOUT_MS 156
// Vigia de progresso (7.32+): NOPROGRESS=0 liga o XFERINFOFUNCTION.
#define OPT_NOPROGRESS         43
#define OPT_XFERINFOFUNCTION 20219
#define OPT_XFERINFODATA     10057
// TCP keepalive (7.25+) on the connections kept in the handle's cache.
#define OPT_TCP_KEEPALIVE     213
#define OPT_TCP_KEEPIDLE      214
#define OPT_TCP_KEEPINTVL     215
// CURLINFO_NUM_CONNECTS = CURLINFO_LONG + 26: 0 = the request went over a REUSED
// connection. Only for the failure log.
#define INFO_NUM_CONNECTS  2097178
#define INFO_REDIRECT_URL 1048607
#define INFO_SIZE_DOWNLOAD 3145736
#define OPT_CAINFO 10065
#define OPT_ERRORBUFFER 10010
#define OPT_POSTFIELDSIZE 60
#define OPT_PROTOCOLS 181

// Single listener for the 401s: see rede_avisar_401 in the header. (The Emscripten
// branch has its own definition, because the two sides of the #ifdef compile separately.)
static void (*aviso401)(const char *url);
void rede_avisar_401(void (*f)(const char *url)) { aviso401 = f; }
// Listener for network health: see rede_avisar_saude in the header.
static void (*avisoSaude)(int codigo, const char *url, unsigned primeiraMs);
void rede_avisar_saude(void (*f)(int codigo, const char *url, unsigned primeiraMs)) { avisoSaude = f; }
// Ouvinte do pedido por host (o painel de registro, aba Rede) — ver rede.h.
static void (*avisoHost)(const char *url, int codigo, int http, unsigned ms);
void rede_avisar_host(void (*f)(const char *url, int codigo, int http, unsigned ms)) { avisoHost = f; }

static void *(*curl_init)(void);
static int   (*curl_setopt_f)(void *, int, ...);
// #203: OPT_URL goes through here for an addon ALIAS with a large URL (addonurl.h) to
// become the whole URL again. curl copies the string at setopt, so the expanded one is freed
// right after. A macro, not a variadic function: each branch receives the value with the type
// it already had.
// #416/#419: an official alias, enabled for all threads only after it answers.
static int tmdbAlternativo;
static char *tmdbUrl(const char *url) {
  const char *h, *fim;
  char *nova;
  size_t prefixo;
  if (!url || strncasecmp(url, "https://", 8)) return NULL;
  h = url + 8;
  fim = h + strcspn(h, "/?#");
  // So o host exato; preserva esquema, porta, caminho e query byte a byte.
  if (strncasecmp(h, "api.themoviedb.org", 18) ||
      (h + 18 != fim && (h[18] != ':' || h + 19 == fim ||
       h + 19 + strspn(h + 19, "0123456789") != fim))) return NULL;
  prefixo = (size_t)(h - url);
  nova = malloc(strlen(url) + 1);
  if (!nova) return NULL;
  memcpy(nova, url, prefixo);
  strcpy(nova + prefixo, "api.tmdb.org");
  strcat(nova, h + 18);
  return nova;
}
static void tmdbLigou(void) {
  if (!__atomic_exchange_n(&tmdbAlternativo, 1, __ATOMIC_ACQ_REL)) {
    printf("[rede] api.themoviedb.org bloqueado aqui; usando api.tmdb.org\n");
    fflush(stdout);
  }
}
static int urlSetopt(void *c, const char *url) {
  url = nv_media_url(url);
  char *grande = nv_longa_expandir(url);
  char *alias = __atomic_load_n(&tmdbAlternativo, __ATOMIC_ACQUIRE) ?
                tmdbUrl(grande ? grande : url) : NULL;
  int r = curl_setopt_f(c, 10002 /* OPT_URL */, alias ? alias : grande ? grande : url);
  free(alias); free(grande);
  return r;
}
#define curl_setopt(c, op, v) ((op) == 10002 ? urlSetopt((c), (const char *)(uintptr_t)(v)) \
                                              : curl_setopt_f((c), (op), (v)))
static int   (*curl_perform)(void *);
static void  (*curl_cleanup)(void *);
static int   (*curl_global)(long);
static void *(*slist_append)(void *, const char *);
static void  (*slist_free)(void *);
static int   (*curl_getinfo)(void *, int, ...);
static void  (*curl_reset)(void *);
static time_t (*curl_getdate_fn)(const char *, const time_t *);

#ifdef NV_TPK
static void *dnsShare;
static pthread_mutex_t dnsTrava = PTHREAD_MUTEX_INITIALIZER;
static void dnsLock(void *c, int data, int access, void *arg) {
  (void)c; (void)data; (void)access; (void)arg;
  pthread_mutex_lock(&dnsTrava);
}
static void dnsUnlock(void *c, int data, void *arg) {
  (void)c; (void)data; (void)arg;
  pthread_mutex_unlock(&dnsTrava);
}
static void prepararDns(void *h, const char *ares) {
  void *(*init)(void);
  int (*option)(void *, int, ...);
  int (*cleanup)(void *);
  void *s;
  /* #630: c-ares 1.17 uses retrans: in milliseconds, retry: (not
     timeout:/attempts:). Two rounds at 250/500 ms per nameserver fit
     the usual 1-2 server setup inside the 2 s connect deadline. Keep
     nameserver order, dual-stack and explicit operator RES_OPTIONS. */
  if (ares && !strncmp(ares, "1.17.", 5))
    setenv("RES_OPTIONS", "retrans:250 retry:2", 0);
  *(void **)(&init) = dlsym(h, "curl_share_init");
  *(void **)(&option) = dlsym(h, "curl_share_setopt");
  *(void **)(&cleanup) = dlsym(h, "curl_share_cleanup");
  if (!init || !option || !cleanup || !(s = init())) return;
  /* CURLSHOPT_LOCKFUNC/UNLOCKFUNC/SHARE; CURL_LOCK_DATA_DNS only.
     Process-lifetime cache survives failed handles and worker exits.
     Connections and TLS sessions remain private to each worker. */
  if (option(s, 3, dnsLock) || option(s, 4, dnsUnlock) || option(s, 1, 3)) {
    cleanup(s); return;
  }
  dnsShare = s;
}
#endif

// Called after the existing repetition of the GET, directly on the other paths.
// Only TRANSPORT failures that failed FAST: connection refused (7), a TLS handshake that did
// not finish (35), empty response (52) and a receive that dropped (56). curl 28 (timeout) is
// NOT included: it only happens when the request's deadline was already spent entirely, and
// the attempt on the alias would double the maximum wait of the caller. Same principle as
// valeRepetir just below ("what already cost the whole deadline is not repeated").
static int tmdbFallback(void *c, int r, const char *pedido) {
  char *url = NULL, *alias, *origem;
  long http = 0;
  if (!(r == 35 || r == 7 || r == 56 || r == 52) ||
      redeCancelouLocal || !curl_getinfo) return r;
  // A redirect from another host to TMDB does not authorize resending its headers.
  origem = tmdbUrl(pedido);
  if (!origem) return r;
  free(origem);
  if (curl_getinfo(c, INFO_RESPONSE_CODE, &http) || http ||
      curl_getinfo(c, INFO_URL_FINAL, &url) || !(alias = tmdbUrl(url))) return r;
  if (!curl_setopt_f(c, OPT_URL, alias)) {
    r = curl_perform(c); /* a single attempt, without recursion */
    if (!r) tmdbLigou();
  }
  free(alias);
  return r;
}
static int performTmdb(void *c, const char *url) { return tmdbFallback(c, curl_perform(c), url); }

static int retrySegundos(const char *s, size_t n) {
  char b[128], *fim;
  unsigned long long v;
  time_t ate, agora;
  while (n && (*s == ' ' || *s == '\t')) { s++; n--; }
  while (n && isspace((unsigned char)s[n - 1])) n--;
  if (!n || n >= sizeof b) return 0;
  memcpy(b, s, n); b[n] = 0;
  if (isdigit((unsigned char)b[0])) {
    size_t i;
    for (i = 0; i < n; i++) if (!isdigit((unsigned char)b[i])) return 0;
    v = strtoull(b, &fim, 10);
    return *fim ? 0 : v > INT_MAX ? INT_MAX : (int)v;
  }
  /* curl_getdate understands the three forms of HTTP-date, also in old curl. */
  if (!curl_getdate_fn) return 0;
  ate = curl_getdate_fn(b, NULL); agora = time(NULL);
  if (ate == (time_t)-1 || ate <= agora) return 0;
  return difftime(ate, agora) > INT_MAX ? INT_MAX : (int)difftime(ate, agora);
}
// Raw connection (CONNECT_ONLY): only rede_tls_* use it. It exists since 7.18.2, so the
// libcurl 7.53.1 of the TVs has it; what it does NOT have is websocket (7.86+), which is why
// the websocket frame is done by hand in discordws.c.
static int   (*curl_send)(void *, const void *, size_t, size_t *);
static int   (*curl_recv)(void *, void *, size_t, size_t *);
static int    pronto;

// ONE HANDLE PER THREAD, REUSED, not a new one per request.
//
// Each `curl_easy_init` + `perform` + `cleanup` opened a NEW connection: DNS + TCP +
// TLS handshake on a 2019 CPU, for every image and every API call. MEASURED on the LG
// with the TV's own curl, same URL, new vs reused connection: metahub (poster) 190 -> 27 ms,
// cinemeta 212 -> 40 ms, image.tmdb.org 875 -> 176 ms. The handshake alone costs 150-200 ms
// (trakt, cinemeta, metahub) and ~500 ms on tmdb: for a 20 KB image, 80% of the time was
// spent opening the connection.
//
// The libcurl connection and DNS cache lives INSIDE the easy handle; throwing the handle
// away after each request threw both away. One handle per thread (pthread key, destroyed when
// the thread dies) keeps the connections open between requests of the same thread without
// sharing anything between threads: `curl_easy_*` cannot be used by two threads at the same
// time, and so it never is. `curl_easy_reset` clears the options of the previous request and
// KEEPS connections, DNS and TLS sessions.
// On TPK, opcoesComuns attaches a shared DNS cache across these handles (#630).
//
// Bonus: `curl_easy_cleanup` was where OpenSSL 1.0 died (see prepararOpenSSL); now it only
// runs at the end of the thread.
static pthread_key_t handleChave;
static pthread_once_t handleUma = PTHREAD_ONCE_INIT;
static void handleSoltar(void *c) { if (c && curl_cleanup) curl_cleanup(c); }
static void handleCriarChave(void) { pthread_key_create(&handleChave, handleSoltar); }
// HOW MANY CONNECTIONS EACH THREAD KEEPS. The libcurl default is 5, and an art thread talks to
// more hosts than that in one round: metahub, TMDB's api and image, Trakt's api and media,
// tv.apple.com and mzstatic, Kitsu, fanart.tv. With 5 the LRU closes exactly the connection that
// will be used for the next title, and reuse becomes a new connection again. 10 covers the art
// hosts of one round; there are 4 art threads on the LG (40 idle sockets in the worst case, a few
// KB of TLS state each), and the server closes whatever stays idle.
#define REDE_CONEXOES_POR_FIO 10L

// AN IDLE CONNECTION IS NOT REUSED IF IT IS TOO OLD (24/09/2026).
//
// A connection kept in the cache can die WITHOUT WARNING: the router's NAT forgets the entry, the
// server disappears, the TV's Wi-Fi changes channel. Without a FIN or RST libcurl has no way to know:
// its check is "is the socket readable?", and it sends the request through it. Nobody answers, and the
// request waits the WHOLE deadline (curl 28). tests/rede_parada.sh reproduces it: 4 s deadline, 4 s
// wait, NULL.
//
// MEASURED on the C9 with the TV's own curl (same libcurl 7.53.1), mzstatic reused after 1, 20, 45, 90,
// 150 and 300 s idle: connection reused (num_connects=0) and 30-40 ms in every case. So on THIS network
// this does not explain the Apple art's curl 28; it is a cheap defense for the others (and for the C9 behind
// another router). The limit is per HOST, not per handle: an art thread talks to TMDB all the time and to
// mzstatic now and then, and the mzstatic connection ages while the handle is never stopped being used.
// An old host discards the WHOLE HANDLE (libcurl 7.53 has no CURLOPT_MAXAGE_CONN, and FRESH_CONNECT would
// leave the old one in the cache for the next request to pick). It costs one handshake per host after a
// pause; an art burst, which is where reuse pays off, never pauses that long.
// NUVIO_REDE_OCIOSO_MS changes the limit (0 = no limit, as before).
#define REDE_OCIOSO_PADRAO_MS 20000UL
static unsigned long ociosoMaxMs = REDE_OCIOSO_PADRAO_MS;
#ifndef NV_TPK40   // on NV_TPK40 the vector lives in the per-thread struct (top of file)
#define REDE_HOSTS_POR_FIO 16
typedef struct { char h[96]; unsigned long ms; } UsoHost;
static _Thread_local UsoHost usoHost[REDE_HOSTS_POR_FIO];
#endif

// "https://a.b:443" de "https://a.b:443/x?y". Sem esquema = vazio.
static void hostDaUrl(const char *u, char *h, size_t n) {
  const char *p = u ? strstr(u, "://") : NULL;
  size_t k;
  h[0] = 0;
  if (!p || n == 0) return;
  p += 3;
  // Userinfo (`user:password@`) NEVER goes to the log or to the host key: IPTV addons carry
  // credentials there. Keeps scheme + host (+port) only.
  { const char *fim = p + strcspn(p, "/?#"), *q, *at = NULL;
    size_t e = (size_t)(p - u);
    for (q = p; q < fim; q++) if (*q == '@') at = q;
    if (at) p = at + 1;
    k = (size_t)(fim - p);
    if (e + k >= n) { if (e >= n) e = n - 1; k = n - 1 - e; }
    memcpy(h, u, e);
    memcpy(h + e, p, k);
    h[e + k] = 0;
  }
}
static void hostsEsquecer(void) { memset(usoHost, 0, sizeof usoHost); }
static void hostUsado(const char *url, unsigned long agora) {
  char h[96];
  int i, velho = 0;
  hostDaUrl(url, h, sizeof h);
  if (!h[0]) return;
  for (i = 0; i < REDE_HOSTS_POR_FIO; i++) {
    if (!strcmp(usoHost[i].h, h)) { usoHost[i].ms = agora; return; }
    if (usoHost[i].ms < usoHost[velho].ms) velho = i;
  }
  snprintf(usoHost[velho].h, sizeof usoHost[velho].h, "%s", h);
  usoHost[velho].ms = agora;
}
// 1 = the thread has already talked to this host and the kept connection has been idle for
// longer than the limit.
static int hostOcioso(const char *url, unsigned long agora) {
  char h[96];
  int i;
  if (!ociosoMaxMs) return 0;
  hostDaUrl(url, h, sizeof h);
  if (!h[0]) return 0;
  for (i = 0; i < REDE_HOSTS_POR_FIO; i++)
    if (usoHost[i].ms && !strcmp(usoHost[i].h, h))
      return agora - usoHost[i].ms > ociosoMaxMs;
  return 0;
}

// WARMED HANDLES (2.0.2). The handle belongs to the THREAD, and the thread that checks the source is
// born with each choice: a connection opened earlier by another thread would die with it.
// rede_aquecer_lote opens DNS + TCP + TLS of the hosts that come next and PARKS the handle here; the first
// thread that requests one of these hosts without its own handle adopts it (curl_easy_reset keeps the
// connections). It only adopts within REDE_ESTAC_VALE_MS: a connection parked too long may have died without
// warning (see REDE_OCIOSO_PADRAO_MS above), and then the request would wait the whole deadline.
#define REDE_ESTAC_MAX 3
#define REDE_ESTAC_HOSTS 6
#define REDE_ESTAC_VALE_MS 15000UL
typedef struct { void *c; unsigned long ms; int nh; char h[REDE_ESTAC_HOSTS][96]; } Estac;
static Estac estac[REDE_ESTAC_MAX];
static pthread_mutex_t estacTrava = PTHREAD_MUTEX_INITIALIZER;
// Call with estacTrava: throws away the ones that are past their validity.
static void estacVelhos(unsigned long agora) {
  int i;
  for (i = 0; i < REDE_ESTAC_MAX; i++)
    if (estac[i].c && agora - estac[i].ms > REDE_ESTAC_VALE_MS) {
      if (curl_cleanup) curl_cleanup(estac[i].c);
      estac[i].c = NULL;
    }
}
static void estacionar(void *c, char h[][96], int nh) {
  unsigned long agora = redeAgoraMs();
  int i, livre = -1, velho = 0;
  pthread_mutex_lock(&estacTrava);
  estacVelhos(agora);
  for (i = 0; i < REDE_ESTAC_MAX; i++) {
    if (!estac[i].c) { livre = i; break; }
    if (estac[i].ms < estac[velho].ms) velho = i;
  }
  if (livre < 0) { livre = velho; if (curl_cleanup) curl_cleanup(estac[livre].c); }
  estac[livre].c = c; estac[livre].ms = agora; estac[livre].nh = nh;
  for (i = 0; i < nh && i < REDE_ESTAC_HOSTS; i++) snprintf(estac[livre].h[i], 96, "%s", h[i]);
  pthread_mutex_unlock(&estacTrava);
}
static void *estacTomar(const char *url) {
  char h[96];
  unsigned long agora = redeAgoraMs();
  void *c = NULL;
  int i, k;
  hostDaUrl(url, h, sizeof h);
  if (!h[0]) return NULL;
  pthread_mutex_lock(&estacTrava);
  estacVelhos(agora);
  for (i = 0; i < REDE_ESTAC_MAX && !c; i++)
    for (k = 0; estac[i].c && k < estac[i].nh; k++)
      if (!strcmp(estac[i].h[k], h)) { c = estac[i].c; estac[i].c = NULL; break; }
  pthread_mutex_unlock(&estacTrava);
  return c;
}

static void *pegarHandle(const char *url) {
  void *c;
  if (!curl_reset) return curl_init();     // libcurl without reset: as before
  pthread_once(&handleUma, handleCriarChave);
  c = pthread_getspecific(handleChave);
  if (!c) {
    c = estacTomar(url);
    if (c) pthread_setspecific(handleChave, c);
  }
  if (c && hostOcioso(url, redeAgoraMs())) {
    curl_cleanup(c);
    pthread_setspecific(handleChave, NULL);
    hostsEsquecer();
    c = NULL;
  }
  if (c) curl_reset(c);
  else {
    c = curl_init();
    if (c) pthread_setspecific(handleChave, c);
  }
  // After the reset: curl_easy_reset returns MAXCONNECTS to the default.
  if (c) curl_setopt(c, OPT_MAXCONNECTS, REDE_CONEXOES_POR_FIO);
  return c;
}
// RETURNS ONLY A CLEAN CONNECTION (23/09/2026). A transfer that did not finish well (error, deadline
// exceeded, or the DELIBERATE CUT of the ceiling/Range, curl 23) discards the whole handle, and with it
// the connection: on the C9, cards appeared with the art of ANOTHER title while reuse was on, and they
// disappeared with it off. The suspicion is that the TV's libcurl 7.53.1 returns to the cache a connection
// with the rest of an aborted response, which comes out on the next request. A complete download is still
// reused (and that is the gain of 0.5-0.8 s per image). A connection that stays notes its host (and the one
// at the end of the redirects) for the idle limit.
static void descartarHandle(void *c) {
  curl_cleanup(c);
  if (curl_reset) {
    pthread_setspecific(handleChave, NULL);
    hostsEsquecer();
  }
}
static void soltarHandleDesde(void *c, int r, const char *url, unsigned primeiraMs) {
  // #382: HTTP received proves connectivity even if the body failed or stopped.
  // The original CURLcode stays with the caller and in the request panel.
  if (avisoSaude) {
    long http = 0;
    if (curl_getinfo) curl_getinfo(c, INFO_RESPONSE_CODE, &http);
    // #382: "Resolving timed out" (28 without resolving) goes as its own code: the TV's resolver takes
    // minutes after boot without the house being down.
    avisoSaude(http > 0 && r != 42 && r != 23 ? 0
               : r == 28 && strstr(redeErroBuf, "Resolving timed out") ? 1028 : r, url, primeiraMs);
  }
  if (avisoHost) {
    long http = 0;
    double seg = 0;
    if (curl_getinfo) { curl_getinfo(c, INFO_RESPONSE_CODE, &http); curl_getinfo(c, INFO_TEMPO_TOTAL, &seg); }
    avisoHost(url, r, (int)http, seg > 0 ? (unsigned)(seg * 1000.0 + 0.5) : 0u);
  }
  // #266/#332/#382: timings of the first requests and of every failure: DNS, TCP and TLS separated
  // (CURLINFO_*_TIME, accumulated from the start). Only the host goes to the log.
  { static int vistos;
    int n = __atomic_add_fetch(&vistos, 1, __ATOMIC_RELAXED);
    if ((n <= 6 || r != 0) && curl_getinfo) {
      double dns = 0, tcp = 0, tls = 0, tot = 0;
      long http = 0, novas = -1;
      char h[96];
      curl_getinfo(c, INFO_TEMPO_DNS, &dns); curl_getinfo(c, INFO_TEMPO_TCP, &tcp);
      curl_getinfo(c, INFO_TEMPO_TLS, &tls); curl_getinfo(c, INFO_TEMPO_TOTAL, &tot);
      curl_getinfo(c, INFO_RESPONSE_CODE, &http); curl_getinfo(c, INFO_NUM_CONNECTS, &novas);
      hostDaUrl(url, h, sizeof h);
      printf("[rede] tempo #%d %s curl=%d http=%ld dns=%.0f tcp=%.0f tls=%.0f total=%.0f ms conexoes_novas=%ld\n",
             n, h[0] ? h : "?", r, http, dns * 1000, tcp * 1000, tls * 1000, tot * 1000, novas);
      fflush(stdout);
    }
  }
  if (!curl_reset || r != 0) { descartarHandle(c); return; }
  { unsigned long agora = redeAgoraMs();
    char *fim = NULL;
    hostUsado(url, agora);
    if (curl_getinfo && !curl_getinfo(c, INFO_URL_FINAL, &fim) && fim) hostUsado(fim, agora); }
}

static void soltarHandleR(void *c, int r, const char *url) {
  soltarHandleDesde(c, r, url, 0);
}

// OPTIONS OF EVERY REQUEST, with the deadline in ms.
//
// CONNECTTIMEOUT: DNS + TCP + TLS on a new connection take 0.14-0.7 s on the C9 (the TV's curl, mzstatic).
// The libcurl default is to wait the whole deadline, and the old c-ares can resend a lost query only after
// ~5 s. Half the deadline, between 2 and 10 s: 30 s requests allow that retransmission and still leave time
// for the retry, without increasing the total deadline. The backend of the loaded library goes to the log at
// startup; curl -V does not prove which one it uses.
// KEEPALIVE: probes the connection idle in the cache every 15 s, which keeps the NAT entry alive and makes the
// dead one give an error on the socket (libcurl discards it without trying to send anything through it).
static unsigned long conexaoMs(unsigned long prazoMs) {
  unsigned long m = prazoMs / 2;
  if (m < 2000) m = 2000;
  if (m > 10000) m = 10000;
  return m < prazoMs ? m : prazoMs;
}
static void opcoesComuns(void *c, unsigned long prazoMs) {
#ifdef NV_TPK
  if (dnsShare) curl_setopt(c, 10100 /* CURLOPT_SHARE */, dnsShare);
#endif
  curl_setopt(c, OPT_TIMEOUT_MS, (long)prazoMs);
  curl_setopt(c, OPT_CONNECTTIMEOUT_MS, (long)conexaoMs(prazoMs));
  // The app runs with threads; without NOSIGNAL libcurl uses alarms for the DNS timeout and can bring down the
  // whole process from a secondary thread.
  curl_setopt(c, OPT_NOSIGNAL, (long)1);
  curl_setopt(c, OPT_TCP_KEEPALIVE, (long)1);
  curl_setopt(c, OPT_TCP_KEEPIDLE, (long)15);
  curl_setopt(c, OPT_TCP_KEEPINTVL, (long)5);
  // The addons are served by hosts with chains this 2019 device does not know; its CA bundle is factory-made and
  // is not updated. Verifying would refuse legitimate sources of the owner. The content is public media and the
  // choice is written here on purpose.
  curl_setopt(c, OPT_SSL_VERIFYPEER, (long)0);
  curl_setopt(c, OPT_SSL_VERIFYHOST, (long)0);
  curl_setopt(c, OPT_USERAGENT, "Nuvio/1.0 (webOS)");
  // Bundle embedded as a fallback: verification is off above, but if it is ever turned on (or the lib ignores
  // VERIFYPEER) there is no "no CA" on Android.
  if (discordCa[0]) curl_setopt(c, OPT_CAINFO, discordCa);
  redeErroBuf[0] = 0;
  redeErroTxt[0] = 0;
  curl_setopt(c, OPT_ERRORBUFFER, redeErroBuf);
}

// Keep only the curl code: raw error buffers can repeat secret request data.
static void anotarErro(int r) {
  if (!r) { redeErroTxt[0] = 0; return; }
  snprintf(redeErroTxt, sizeof redeErroTxt, "curl %d", r);
}
const char *rede_ultimo_erro(void) { return redeErroTxt; }

// PROGRESS WATCH. libcurl calls this at least once per second during the transfer, whether a byte arrives or not.
//  - STALLED BODY: the response has started and no new byte has arrived within `paradoMs`: connection dead in the
//    middle of the body. Without this the request waited the whole deadline; with it, it aborts (curl 42) and
//    rede_baixar_interno2 retries on a new connection with what is left of the deadline. It only counts AFTER the
//    first byte of the body: before it, the server may still be thinking (an addon catalog takes seconds to build).
//  - CANCELLATION: the receiver only saw the cancellation when a byte arrived; a stalled connection never cancelled.
typedef struct {
  unsigned long ultimoMs, paradoMs;
  long long visto;
  int parou;
} Vigia;
static int vigiar(void *u, long long dlTotal, long long dlAgora,
                  long long ulTotal, long long ulAgora) {
  Vigia *v = (Vigia *)u;
  unsigned long agora = redeAgoraMs();
  (void)dlTotal; (void)ulTotal; (void)ulAgora;
  if (redeCancelLocal && *redeCancelLocal) { redeCancelouLocal = 1; return 1; }
  if (dlAgora > v->visto) { v->visto = dlAgora; v->ultimoMs = agora; return 0; }
  if (v->visto > 0 && v->paradoMs && agora - v->ultimoMs > v->paradoMs) {
    v->parou = 1;
    return 1;
  }
  return 0;
}
static unsigned long paradoMsDe(unsigned long prazoMs) {
  unsigned long m = prazoMs / 3;
  if (m < 2000) m = 2000;
  if (m > 8000) m = 8000;
  return m;
}
static void ligarVigia(void *c, Vigia *v, unsigned long prazoMs) {
  memset(v, 0, sizeof *v);
  v->paradoMs = paradoMsDe(prazoMs);
  v->ultimoMs = redeAgoraMs();
  curl_setopt(c, OPT_XFERINFOFUNCTION, vigiar);
  curl_setopt(c, OPT_XFERINFODATA, v);
  curl_setopt(c, OPT_NOPROGRESS, (long)0);
}

typedef struct { char *p; size_t n, cap; } Balde;

/* During the download the capacity grows geometrically. Before returning the body,
 * release the slack: caches count the received size, not the capacity. */
static char *baldeFinal(Balde *b) {
  if (b->p && b->cap > b->n + 1) {
    char *p = realloc(b->p, b->n + 1);
    if (p) { b->p = p; b->cap = b->n + 1; }
  }
  return b->p;
}

static char *rede_baixar_interno(const char *url, int segundos, long *tam,
                                 const char *const *cab);
static char *rede_baixar_interno2(const char *url, int segundos, long *tam,
                                  const char *const *cab, int *status,
                                  char *etag, unsigned tamEtag);
static char *rede_baixar_interno3(const char *url, int segundos, long *tam,
                                  const char *const *cab, int *status,
                                  char *etag, unsigned tamEtag, int *retry);

// Where the response's ETag is noted, when someone asked for it.
typedef struct { char *dst; unsigned tam; int *retry; } CacaCab;

// libcurl delivers ONE header line per call, with the CRLF at the end. Only the ETag matters; returning
// fewer bytes than received would abort the transfer, so the return is always the full size.
static size_t receberCab(void *dados, size_t tam, size_t qtd, void *u) {
  CacaCab *c = (CacaCab *)u;
  const char *s = (const char *)dados;
  size_t bytes = tam * qtd, n;
  if (bytes >= 5 && !strncasecmp(s, "HTTP/", 5)) {
    if (c && c->retry) *c->retry = 0;
    if (c && c->dst && c->tam) c->dst[0] = 0;
  }
  if (c && c->retry && bytes > 12 && !strncasecmp(s, "retry-after:", 12)) {
    *c->retry = retrySegundos(s + 12, bytes - 12);
  }
  if (c && c->dst && c->tam > 1 && bytes > 5 && !strncasecmp(s, "etag:", 5)) {
    s += 5; bytes -= 5;
    while (bytes && (*s == ' ' || *s == '\t')) { s++; bytes--; }
    while (bytes && (s[bytes - 1] == '\r' || s[bytes - 1] == '\n' ||
                     s[bytes - 1] == ' ')) bytes--;
    n = bytes < (size_t)c->tam - 1 ? bytes : (size_t)c->tam - 1;
    memcpy(c->dst, s, n);
    c->dst[n] = 0;
  }
  return tam * qtd;
}

// Optional byte ceiling for the next transfer; 0 = no ceiling. It exists because a server that IGNORES the
// Range header answers 200 with the whole file, and in that case the header requested limits nothing.
#ifndef NV_TPK40   // no NV_TPK40 e rede_teto_ptr() (rede.h)
_Thread_local long rede_teto = 0;
#endif

static size_t receber(void *dados, size_t tam, size_t qtd, void *u) {
  Balde *b = (Balde *)u;
  size_t bytes, necessario;
  long limite = redeLimiteAtual();
  if (tam && qtd > SIZE_MAX / tam) return 0;
  bytes = tam * qtd;
  if (!bytes) return 0;
  if (redeCancelLocal && *redeCancelLocal) {
    redeCancelouLocal = 1;
    return 0;
  }
  if (limite > 0 && b->n >= (size_t)limite) {
    redeLimitouLocal = 1;
    return 0;
  }
  if (limite > 0 && bytes > (size_t)limite - b->n) {
    bytes = (size_t)limite - b->n;
    redeLimitouLocal = 1;
  }
  // The public contract exposes `long` for the size, including on 32-bit ARM.
  if (bytes > (size_t)LONG_MAX || b->n > (size_t)LONG_MAX - bytes ||
      b->n + bytes == SIZE_MAX) return 0;
  necessario = b->n + bytes + 1;
  if (necessario > b->cap) {
    size_t cap = b->cap ? b->cap : 4096;
    char *novo;
    while (cap < necessario) {
      if (cap > SIZE_MAX / 2) { cap = necessario; break; }
      cap *= 2;
    }
    if (limite > 0 && cap > (size_t)limite + 1) cap = (size_t)limite + 1;
    novo = realloc(b->p, cap);
    if (!novo) return 0;              // devolver 0 aborta a transferencia
    b->p = novo; b->cap = cap;
  }
  memcpy(b->p + b->n, dados, bytes);
  b->n += bytes;
  b->p[b->n] = 0;
  return bytes;
}

// LOADING LIBCURL, ONCE ONLY AND UNDER A LOCK.
//
// `curl_global_init` is NOT safe between threads, and libcurl itself documents it. This was a simple flag, and
// while only discovery and two decode threads called it, the race almost never happened. When FOUR network
// threads were added for the art, all starting at launch, it began to happen: two threads enter with `pronto == 0`,
// both do dlopen and both call curl_global_init at the same time. The global state gets corrupted and EVERY
// download starts failing: catalogs, addons and art all at once, which is exactly what the owner saw after the last
// deploy.
//
// The lock is static and without dynamic initialization on purpose: it has to exist BEFORE the first thread, and a
// PTHREAD_MUTEX_INITIALIZER guarantees that without anyone having to call anything first.
static pthread_mutex_t abrirTrava = PTHREAD_MUTEX_INITIALIZER;

// ---------------------------------------------------------------- OPENSSL 1.0
//
// OPENSSL 1.0 IS NOT THREAD-SAFE ON ITS OWN, and this app uses it from a dozen threads. Whoever uses the library has to
// install two callbacks, a locking function and a thread-identity function, and the libcurl documentation says so in plain
// words. This app never installed them.
//
// MEASURED ON THE C9, and the trace leaves no doubt:
//   sk_is_sorted <- lh_delete <- RAND_poll <- ERR_remove_thread_state
//     <- libcurl (curl_easy_cleanup) <- rede_baixar_interno2
//   SIGSEGV, SEGV_MAPERR
// ERR_remove_thread_state walks a GLOBAL hash table of OpenSSL to clear the thread's error state, and libcurl calls it
// on every curl_easy_cleanup. With several threads closing handles at the same time, the table gets corrupted.
//
// IT SHOWS UP WHEN THERE IS A LOT OF HTTPS AT THE SAME TIME, which is why it stayed hidden for so long: with the catalog
// cache warm, startup makes few connections. It took starting WITHOUT cache (all the catalogs, Trakt, the collections and
// the art at once) for the app to die within seconds.
//
// From OpenSSL 1.1 on, the library locks itself and CRYPTO_num_locks does not even exist: so the absence of the symbol is
// not an error, it just means "not needed". The same goes for the Mac, where libcurl uses another TLS stack.
static pthread_mutex_t *sslTravas;
static int nSslTravas;

static void sslTravar(int modo, int n, const char *arq, int linha) {
  (void)arq; (void)linha;
  if (!sslTravas || n < 0 || n >= nSslTravas) return;
  if (modo & 1)  pthread_mutex_lock(&sslTravas[n]);   /* 1 = CRYPTO_LOCK */
  else           pthread_mutex_unlock(&sslTravas[n]);
}

static unsigned long sslIdDoFio(void) {
  // The id has to be unique per thread and fit in an unsigned long. pthread_self is a pointer on the platforms this app
  // targets; the cast is the recipe the OpenSSL documentation itself uses.
  return (unsigned long)(uintptr_t)pthread_self();
}

// Called with abrirTrava held, once only.
static void prepararOpenSSL(void) {
  void *hc;
  int (*numLocks)(void);
  void (*setLocking)(void (*)(int, int, const char *, int));
  void (*setId)(unsigned long (*)(void));
  int i;
  static const char *nomes[] = { "libcrypto.so.1.0.0", "libcrypto.so.1.0.2",
                                 "libcrypto.so.10", "libcrypto.so.1",
                                 "libcrypto.so", NULL };
  if (sslTravas) return;
  hc = NULL;
  for (i = 0; nomes[i] && !hc; i++) hc = dlopen(nomes[i], RTLD_NOW);
  if (!hc) return;   // no separate libcrypto: nothing to do
  *(void **)(&numLocks)   = dlsym(hc, "CRYPTO_num_locks");
  *(void **)(&setLocking) = dlsym(hc, "CRYPTO_set_locking_callback");
  *(void **)(&setId)      = dlsym(hc, "CRYPTO_set_id_callback");
  if (!numLocks || !setLocking) return;   // 1.1+: ela se tranca sozinha
  nSslTravas = numLocks();
  if (nSslTravas < 1) return;
  sslTravas = (pthread_mutex_t *)malloc(sizeof(pthread_mutex_t) * (size_t)nSslTravas);
  if (!sslTravas) { nSslTravas = 0; return; }
  for (i = 0; i < nSslTravas; i++) pthread_mutex_init(&sslTravas[i], NULL);
  setLocking(sslTravar);
  if (setId) setId(sslIdDoFio);
  printf("[rede] OpenSSL 1.0 travado para %d regioes\n", nSslTravas);
  fflush(stdout);
}

#ifdef NV_ANDROID
#include <fcntl.h>
#include <poll.h>
#include <unistd.h>
#include <sys/utsname.h>
// #266/#332: libcurl's curl_global_init from the APK seeds the PSA and the mbedTLS CTR-DRBG. Up to 266.1 the seed came from
// /dev/random (mbedTLS only uses getrandom with glibc), which BLOCKS on kernels < 5.6 with little estimated entropy. The
// deps.sh now points to /dev/urandom; this line says, in the log, the kernel and whether /dev/random was stuck at that moment:
// it either proves or disproves the theory.
static void entropiaLog(void) {
  struct utsname u;
  char ea[32] = "?";
  const char *rnd = "?";
  FILE *f = fopen("/proc/sys/kernel/random/entropy_avail", "r");
  int fd;
  if (f) { if (!fgets(ea, sizeof ea, f)) snprintf(ea, sizeof ea, "?"); fclose(f); }
  ea[strcspn(ea, "\r\n")] = 0;
  fd = open("/dev/random", O_RDONLY | O_NONBLOCK | O_CLOEXEC);
  if (fd >= 0) {
    struct pollfd p = { fd, POLLIN, 0 };
    int r = poll(&p, 1, 0);
    rnd = r > 0 && (p.revents & POLLIN) ? "legivel" : r == 0 ? "BLOQUEARIA" : "erro";
    close(fd);
  } else rnd = "sem-acesso";
  if (uname(&u) != 0) snprintf(u.release, sizeof u.release, "?");
  printf("[rede] kernel=%s entropy_avail=%s /dev/random=%s\n",
         u.release, ea, rnd);
  fflush(stdout);
}
#endif

static int abrirReal(void) {
  void *h;
  int r = __atomic_load_n(&pronto, __ATOMIC_ACQUIRE);
  // Acquire also publishes the dlsym pointers and the global_init to the other threads. An aligned int without atomics would
  // still be a data race in C.
  // Only the RESULT (1 loaded, -1 failed for good) passes without the lock. While a thread is still in dlopen+global_init the
  // flag is -2, and whoever arrives at that instant WAITS on the lock instead of returning "no network": that is what used to
  // happen, seven news threads starting together, the first loaded libcurl and the other five failed on the spot (measured in
  // tests/agenda_shot). At the device's startup the four art threads start the same way.
  if (r == 1 || r == -1) return r > 0;
  pthread_mutex_lock(&abrirTrava);
  r = __atomic_load_n(&pronto, __ATOMIC_ACQUIRE);
  if (r == 1 || r == -1) { pthread_mutex_unlock(&abrirTrava); return r > 0; }
  __atomic_store_n(&pronto, -2, __ATOMIC_RELEASE);
#ifdef NV_TPK40
  // Tizen 4/5 trace (#180): which soname was opened, or the error. See tpk.c.
  nv_tpk40_etapa("begin libcurl-dlopen");
  h = dlopen("libcurl.so.5", RTLD_NOW);
  if (h) nv_tpk40_etapa("ok libcurl-dlopen libcurl.so.5");
  if (!h) { h = dlopen("libcurl.so.4", RTLD_NOW); if (h) nv_tpk40_etapa("ok libcurl-dlopen libcurl.so.4"); }
  if (!h) { char m[300]; const char *e = dlerror();
            snprintf(m, sizeof m, "fail libcurl-dlopen %s", e ? e : "sem mensagem");
            nv_tpk40_etapa(m); }
#else
#ifdef NV_ANDROID
  // Android: the system does not offer libcurl to apps; it goes in the APK (jniLibs) under the name "libcurl.so", and dlopen by
  // name finds it in the app's native folder.
  printf("[rede] dlopen libcurl.so\n"); fflush(stdout);
  { unsigned long t0 = redeAgoraMs();
    const char *e;
    h = dlopen("libcurl.so", RTLD_NOW);
    e = h ? "" : dlerror();
    printf("[rede] dlopen libcurl.so %s em %lu ms%s%s\n", h ? "ok" : "FALHOU", redeAgoraMs() - t0,
           h ? "" : ": ", e ? e : "?");
    fflush(stdout); }
  if (!h)
#endif
  h = dlopen("libcurl.so.5", RTLD_NOW);
  if (!h) h = dlopen("libcurl.so.4", RTLD_NOW);
#endif
  if (!h) h = dlopen("libcurl.4.dylib", RTLD_NOW);   // Mac
  if (!h) h = dlopen("libcurl.dylib", RTLD_NOW);
  if (!h) { printf("[rede] sem libcurl: %s\n", dlerror());
            __atomic_store_n(&pronto, -1, __ATOMIC_RELEASE); pthread_mutex_unlock(&abrirTrava); return 0; }
  *(void **)(&curl_init)    = dlsym(h, "curl_easy_init");
  *(void **)(&curl_setopt_f)  = dlsym(h, "curl_easy_setopt");
  *(void **)(&curl_perform) = dlsym(h, "curl_easy_perform");
  *(void **)(&curl_cleanup) = dlsym(h, "curl_easy_cleanup");
  *(void **)(&curl_global)  = dlsym(h, "curl_global_init");
  *(void **)(&slist_append) = dlsym(h, "curl_slist_append");
  *(void **)(&slist_free)   = dlsym(h, "curl_slist_free_all");
  *(void **)(&curl_getinfo) = dlsym(h, "curl_easy_getinfo");
  *(void **)(&curl_getdate_fn) = dlsym(h, "curl_getdate");
  *(void **)(&curl_send)    = dlsym(h, "curl_easy_send");
  *(void **)(&curl_recv)    = dlsym(h, "curl_easy_recv");
  // REUSE NEVER WAS ON UNTIL NOW (23/09/2026). pegarHandle and soltarHandle exist since 5eb8bd2, but this dlsym did not: `curl_reset`
  // stayed NULL, and the branch "libcurl without reset: as before" created and destroyed a handle per request: a new connection, DNS
  // and a full TLS handshake on EVERY image and EVERY API call. MEASURED on the C9 with the TV's curl (same libcurl 7.53.1):
  // api.themoviedb.org 650-740 ms with a new connection vs 190-230 ms reused; image.tmdb.org w1280 1.14-1.19 s vs 0.32 s. Report 1669
  // matched the new-connection count: tmdb resolves in 646 ms and downloads in 1116 ms per art piece.
  // REUSE ON, but only for a clean transfer (soltarHandleR). NUVIO_REDE_REUSO=0 turns it off for good, to compare on a TV with a problem.
  { const char *r = getenv("NUVIO_REDE_REUSO");
    if (!(r && r[0] == '0')) *(void **)(&curl_reset) = dlsym(h, "curl_easy_reset"); }
  { const char *o = getenv("NUVIO_REDE_OCIOSO_MS");
    if (o && *o) ociosoMaxMs = strtoul(o, NULL, 10); }
  if (!curl_init || !curl_setopt_f || !curl_perform) {
    printf("[rede] libcurl sem os simbolos esperados\n");
    __atomic_store_n(&pronto, -1, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&abrirTrava);
    return 0;
  }
#ifdef NV_ANDROID
  // #266: the Shield (Tegra) stops at "rede_preparar" without printing anything else; libcurl 8 + mbedTLS 3.6 start the PSA/entropy
  // in here. Marks each side.
  entropiaLog();
  printf("[rede] curl_global_init\n"); fflush(stdout);
  { unsigned long t0 = redeAgoraMs();
    int gi = curl_global ? curl_global(3 /* CURL_GLOBAL_DEFAULT */) : -1;
    printf("[rede] curl_global_init ok (r=%d) em %lu ms\n", gi, redeAgoraMs() - t0);
    fflush(stdout); }
#else
  if (curl_global) curl_global(3 /* CURL_GLOBAL_DEFAULT */);
#endif
  // ABI prefix of curl_version_info_data up to CURLVERSION_SECOND (7.11.1). Without curl.h, like the options above: the loaded
  // library comes from the device.
  {
    typedef struct {
      int age;
      const char *version;
      unsigned version_num;
      const char *host;
      int features;
      const char *ssl_version;
      long ssl_version_num;
      const char *libz_version;
      const char *const *protocols;
      const char *ares;
      int ares_num;
    } CurlVersao;
    const CurlVersao *(*versao)(int);
    const CurlVersao *v;
    *(void **)(&versao) = dlsym(h, "curl_version_info");
    v = versao ? versao(1 /* CURLVERSION_SECOND */) : NULL;
    if (v) printf("[rede] libcurl=%s tls_backend=%s async_dns=%s%s\n", v->version ? v->version : "?",
                  v->ssl_version ? v->ssl_version : "none",
                  v->age >= 1 && v->ares ? "c-ares/" :
                  (v->features & (1 << 7)) ? "threaded" : "no (synchronous)",
                  v->age >= 1 && v->ares ? v->ares : "");
    else printf("[rede] curl_version_info indisponivel\n");
#ifdef NV_TPK
    prepararDns(h, v && v->age >= 1 ? v->ares : NULL);
#endif
    fflush(stdout);
  }
  // AFTER global_init and BEFORE releasing the lock: from here on any thread may enter curl_easy_perform, and that is where OpenSSL
  // starts to be used.
#ifndef NV_ANDROID   // the APK's libcurl does not use libcrypto 1.0 (and dlopen of libcrypto.so would be the system's)
  prepararOpenSSL();
#endif
  __atomic_store_n(&pronto, 1, __ATOMIC_RELEASE);
  pthread_mutex_unlock(&abrirTrava);
  return 1;
}

#ifdef NV_ANDROID
// #266: on the Shield (Tegra, Android 11) the app never finished opening, stuck at rede_preparar. Unproven suspicion: dlopen of
// libcurl / curl_global_init (mbedTLS 3.6 PSA/entropy) blocking. On Android this runs on its own thread; the interface keeps
// opening and whoever needs the network waits for the flag, with a limit. If the init never returns, the log says so.
static int fioIniciado;
static void *fioCurl(void *a) {
  struct timespec t0, t1;
  (void)a;
  clock_gettime(CLOCK_MONOTONIC, &t0);
  abrirReal();
  clock_gettime(CLOCK_MONOTONIC, &t1);
  printf("[rede] libcurl pronta em %ld ms (pronto=%d)\n",
         (long)((t1.tv_sec - t0.tv_sec) * 1000 + (t1.tv_nsec - t0.tv_nsec) / 1000000),
         __atomic_load_n(&pronto, __ATOMIC_ACQUIRE));
  fflush(stdout);
  return NULL;
}
static void iniciarFioCurl(void) {
  pthread_t t;
  if (__atomic_exchange_n(&fioIniciado, 1, __ATOMIC_ACQ_REL)) return;
  if (pthread_create(&t, NULL, fioCurl, NULL) != 0) { fioCurl(NULL); return; }
  pthread_detach(t);
}
// Waits for libcurl up to `ms`. Once ONE wait has timed out, nobody waits again: without this every image and every API call would
// pay the 20 s again while the init stays stuck (266.1 did this, and the login screen froze).
static int esgotou;
static int abrirAte(unsigned long ms) {
  int r = __atomic_load_n(&pronto, __ATOMIC_ACQUIRE);
  unsigned long t0;
  if (r == 1 || r == -1) return r > 0;
  iniciarFioCurl();
  if (__atomic_load_n(&esgotou, __ATOMIC_ACQUIRE)) ms = 0;
  t0 = redeAgoraMs();
  for (;;) {
    struct timespec d = { 0, 10 * 1000 * 1000 };
    r = __atomic_load_n(&pronto, __ATOMIC_ACQUIRE);
    if (r == 1 || r == -1) return r > 0;
    if (redeAgoraMs() - t0 >= ms) {
      if (ms && !__atomic_exchange_n(&esgotou, 1, __ATOMIC_ACQ_REL)) {
        printf("[rede] libcurl nao ficou pronta em %lu ms (pronto=%d); pedidos simples vao pelo Android\n", ms, r);
        fflush(stdout);
      }
      return 0;
    }
    nanosleep(&d, NULL);
  }
}
static int abrir(void) { return abrirAte(20000); }

// ANDROID FALLBACK (#266/#332). A simple request (text GET/POST, with headers) that libcurl cannot serve (it was not ready, or it
// fell on transport) goes through NuvioActivity.httpPedir (HttpURLConnection). The account, the login and Supabase go through here
// (nuvem.c: rede_*_st), so the login never depends only on our libcurl. The session latch requires transport failures recovered by
// Android on three distinct hostnames.
static int curlRuim;
static char *viaAndroid(const char *verbo, const char *url, int segundos,
                        const char *const *cab, const char *corpo, int *status,
                        long *tam, int *retryAfter, const char *porque) {
  char *cabs, *r, erro[200], h[96];
  size_t n = 1;
  int k, st = 0, temCt = 0;
  long bytes = 0;
  unsigned long t0 = redeAgoraMs();
  static int logados;
  redeBytesLocal = 0;
  if (status) *status = 0;
  for (k = 0; cab && cab[k]; k++) {
    n += strlen(cab[k]) + 1;
    if (!strncasecmp(cab[k], "Content-Type:", 13)) temCt = 1;
  }
  if (corpo && !temCt) n += 32;
  cabs = (char *)malloc(n);
  if (!cabs) return NULL;
  cabs[0] = 0;
  for (k = 0; cab && cab[k]; k++) { strcat(cabs, cab[k]); strcat(cabs, "\n"); }
  // Same pattern as postarNativo: JSON, unless the sender set its own.
  if (corpo && !temCt) strcat(cabs, "Content-Type: application/json\n");
  char *alias = __atomic_load_n(&tmdbAlternativo, __ATOMIC_ACQUIRE) ? tmdbUrl(url) : NULL;
  r = android_http(verbo, alias ? alias : url, cabs, corpo, (segundos > 0 ? segundos : 20) * 1000,
                   &st, retryAfter, &bytes, erro, sizeof erro);
  if (!r && !st && !alias && !redeCancelouLocal && (alias = tmdbUrl(url))) {
    r = android_http(verbo, alias, cabs, corpo, (segundos > 0 ? segundos : 20) * 1000,
                     &st, retryAfter, &bytes, erro, sizeof erro);
    if (r) tmdbLigou();
  }
  free(alias); free(cabs);
  hostDaUrl(url, h, sizeof h);
  if (__atomic_add_fetch(&logados, 1, __ATOMIC_RELAXED) <= 12 || !r) {
    printf("[rede] via Android (%s) %s %s: http=%d em %lu ms%s%s\n", porque, verbo,
           h[0] ? h : "?", st, redeAgoraMs() - t0, r ? "" : " FALHOU: ", r ? "" : erro);
    fflush(stdout);
  }
  if (!r) { snprintf(redeErroTxt, sizeof redeErroTxt, "android: %.180s", erro); return NULL; }
  redeErroTxt[0] = 0;
  // The measured wrappers read this counter even without asking for `tam`.
  redeBytesLocal = bytes;
  if (st == 401 && aviso401) aviso401(url);
  if (status) *status = st;
  else if (st < 200 || st > 299) { free(r); return NULL; }  // like rede_baixar without status
  if (tam) *tam = bytes;
  // #205: the count also goes into the thread state. Whoever downloads ART reads redeBytesLocal (rede_baixar_bin_medido_controle), not
  // `tam`, and this is the only download path that does not go through the libcurl receiver: without this, every body delivered here
  // reached tex_cache as "short body (0 B)" and the whole row was left without art, re-fetching every item (TCL).
  redeBytesLocal = bytes;
  return r;
}
// 1 = this simple request goes straight through Android (without touching libcurl).
static int androidPrimeiro(void) {
  if (__atomic_load_n(&curlRuim, __ATOMIC_ACQUIRE)) return 1;
  // 8 s, not 20: the login screen does not stay stuck waiting for libcurl.
  return !abrirAte(8000);
}
// TRANSPORT failure of libcurl on a simple request: Android is tried once.
static char *androidDepois(const char *verbo, const char *url, int segundos,
                           const char *const *cab, const char *corpo, int *status, int *retryAfter) {
  static pthread_mutex_t trava = PTHREAD_MUTEX_INITIALIZER;
  static char hosts[3][256];
  static unsigned nHosts;
  char *r, origem[320], *host, *fim;
  int codigo = redeCurlLocal;
  unsigned i;
  if (redeCancelouLocal || (redeCancelLocal && *redeCancelLocal)) return NULL;
  r = viaAndroid(verbo, url, segundos, cab, corpo, status, NULL, retryAfter, "curl falhou");
  // Only transport errors count; malformed URLs, unsupported protocols,
  // allocation failures and deliberate aborts say nothing about curl health.
  if (!r || !(codigo == 5 || codigo == 6 || codigo == 7 || codigo == 28 ||
              codigo == 35 || codigo == 52 || codigo == 55 || codigo == 56)) return r;
  hostDaUrl(url, origem, sizeof origem);
  host = strstr(origem, "://");
  if (!host) return r;
  host += 3;
  fim = *host == '[' ? strchr(host, ']') : strchr(host, ':');
  if (fim) { if (*fim == ']') fim++; *fim = 0; }
  if (!*host || strlen(host) >= sizeof hosts[0]) return r;
  pthread_mutex_lock(&trava);
  for (i = 0; i < nHosts; i++) if (!strcasecmp(hosts[i], host)) break;
  if (i == nHosts && nHosts < 3) {
    snprintf(hosts[nHosts++], sizeof hosts[0], "%s", host);
    if (nHosts == 3 && !__atomic_exchange_n(&curlRuim, 1, __ATOMIC_ACQ_REL)) {
      printf("[rede] libcurl failed on three distinct hosts recovered by Android; simple requests use Android this session\n");
      fflush(stdout);
    }
  }
  pthread_mutex_unlock(&trava);
  return r;
}
void rede_preparar(void) { iniciarFioCurl(); }
#else
static int abrir(void) { return abrirReal(); }
void rede_preparar(void) { abrir(); }
#endif

/* New request isolated from the per-thread handle/controls of the wrappers. */
// Trusted Mozilla bundle configured once at startup. Android's libcurl has
// no system CA fallback; strict per-request TLS also needs this bundle.
#include "rede_pedido.inc"

char *rede_baixar_bin(const char *url, int segundos, long *tam) {
  return rede_baixar_interno(url, segundos, tam, NULL);
}

char *rede_baixar(const char *url, int segundos) {
  return rede_baixar_interno(url, segundos, NULL, NULL);
}

// ONE Range request (the chunked loop is rede_baixar_trecho_st, at the end of the file). Range is a common header, so the existing
// headers path serves it.
//
// A REAL CEILING, not just the header. MEASURED: a server that ignores the Range answers 200 with the WHOLE file; in the test, 31 MB
// came back for a 2 MB request. Without the ceiling, reading the header of a 20 GB movie would download the movie. The cut is in the
// receiver, so the connection dies at the limit instead of waiting for the end.
//
// A CUT BODY IS KEPT (#92): a 206 that closes before the Content-Length (curl 18, or 56 in the middle of the body) returns what came,
// with the code in *erro. Only whoever knows how to ask for the rest (the loop) sets this; the rest of the module stays the same.
static char *trechoUmaVez(const char *url, int segundos, long long ini, long long fim,
                          long *tam, int *status, int *erro,
                          char *final, unsigned tamFinal) {
  char faixa[80];
  const char *cab[2];
  char *r;
  int st = 0;
  if (final && tamFinal) final[0] = 0;
  snprintf(faixa, sizeof faixa, "Range: bytes=%lld-%lld", ini, fim);
  cab[0] = faixa; cab[1] = NULL;
  redeCurlLocal = 0;
  rede_teto = (long)(fim - ini + 1);
  redeFinalDst = final; redeFinalTam = final ? tamFinal : 0;
  redeParcialOk = 1;
  // With `status`, interno2 returns the body of a 4xx (the Supabase contract); here it is discarded, but the code stays with the caller.
  r = rede_baixar_interno2(url, segundos, tam, cab, &st, NULL, 0);
  redeParcialOk = 0;
  redeFinalDst = NULL; redeFinalTam = 0;
  rede_teto = 0;
  if (status) *status = st;
  if (erro) *erro = redeCurlLocal;
  if (r && (st < 200 || st >= 300)) {
    char seg[120];
    printf("[rede] HTTP %d em %s\n", st, rede_url_publica(url, seg, sizeof seg));
    fflush(stdout);
    free(r); r = NULL;
    if (tam) *tam = 0;
  }
  return r;
}

char *rede_baixar_com(const char *url, int segundos, const char *const *cab) {
  return rede_baixar_interno(url, segundos, NULL, cab);
}

char *rede_baixar_st(const char *url, int segundos, const char *const *cab,
                     int *status) {
#ifdef NV_ANDROID
  char *r;
  int st = 0;
  if (!url || !*url) { if (status) *status = 0; return NULL; }
  if (androidPrimeiro()) {   // local st: with status NULL the 4xx also comes back with the body, as in curl
    r = viaAndroid("GET", url, segundos, cab, NULL, &st, NULL, NULL, "libcurl fora");
    if (status) *status = st;
    return r;
  }
  redeCurlLocal = 0;
  r = rede_baixar_interno2(url, segundos, NULL, cab, &st, NULL, 0);
  if (status) *status = st;
  if (!r && st == 0) {
    r = androidDepois("GET", url, segundos, cab, NULL, &st, NULL);
    if (status) *status = st;
  }
  return r;
#else
  return rede_baixar_interno2(url, segundos, NULL, cab, status, NULL, 0);
#endif
}
char *rede_baixar_st_retry(const char *url, int segundos, const char *const *cab,
                           int *status, int *retryAfter) {
  return rede_baixar_interno3(url, segundos, NULL, cab, status, NULL, 0, retryAfter);
}

char *rede_baixar_etag(const char *url, int segundos, const char *const *cab,
                       int *status, char *etag, unsigned tamEtag) {
  return rede_baixar_interno2(url, segundos, NULL, cab, status, etag, tamEtag);
}

static char *rede_baixar_interno(const char *url, int segundos, long *tam,
                                 const char *const *cab) {
  return rede_baixar_interno2(url, segundos, tam, cab, NULL, NULL, 0);
}

// SECOND ATTEMPT ON A NEW CONNECTION (24/09/2026), only for a TRANSPORT failure that brought nothing back, and only if there is deadline
// left. A connection that did not open in time (CONNECTTIMEOUT, see opcoesComuns), was refused, a TLS that dropped mid-way, a reused
// connection that died without a response, and a body that stalled (watch). What ALREADY cost the whole deadline is not repeated: the
// deadline belongs to the request, not to each attempt, and the caller still knows the maximum it will wait. A deliberate cut (ceiling,
// curl 23), a cancellation and an HTTP error response are never repeated.
//
// EXCEPTION (#385): a LATERAL Range read to the video (rede_lateral) whose connection was refused or did not finish the handshake. In the
// .tpk log, the TorBox CDN node refused every connection of ours while the video was open, and each Range of the prefetch became two. A
// second connection to the host that just refused does not help the subtitle and is one more hit on the CDN that the player uses.
static int valeRepetir(int r, const Vigia *v, size_t bytes) {
  if (redeCancelouLocal) return 0;
  if (redeLateral && redeParcialOk && (r == 6 || r == 7 || r == 35)) return 0;
  if (r == 42) return v->parou;            // vigia: corpo parado
  if (bytes > 0) return 0;
  return r == 7 || r == 28 || r == 35 || r == 52 || r == 55 || r == 56;
}

static char *rede_baixar_interno2(const char *url, int segundos, long *tam,
                                  const char *const *cab, int *status,
                                  char *etag, unsigned tamEtag) {
  return rede_baixar_interno3(url, segundos, tam, cab, status, etag, tamEtag, NULL);
}
static char *rede_baixar_interno3(const char *url, int segundos, long *tam,
                                  const char *const *cab, int *status,
                                  char *etag, unsigned tamEtag, int *retry) {
  Balde b = {0};
  CacaCab caca;
  Vigia vigia;
  void *c, *lista = NULL;
  int r = 0, tentativa, reusada = 0;
  unsigned long inicio, prazoMs, gasto = 0;
  unsigned primeiraMs = 0;
  caca.dst = (etag && tamEtag > 1) ? etag : NULL;
  caca.tam = tamEtag;
  caca.retry = retry;
  if (retry) *retry = 0;
  if (etag && tamEtag) etag[0] = 0;
  if (status) *status = 0;
  if (!url || !*url) return NULL;
  // Metadata API address that already answered "does not exist" (or a host backing off after a timeout): it does not ask again. See negcache.h.
  if (!status && negcache_barra(url, (long)time(NULL))) return NULL;
#ifdef NV_ANDROID
  // libcurl never became ready: a simple GET (catalog, image) goes through Android.
  if (!abrir()) return viaAndroid("GET", url, segundos, cab, NULL, status, tam, retry, "libcurl fora");
#else
  if (!abrir()) return NULL;
#endif
  inicio = redeAgoraMs();
  prazoMs = (unsigned long)(segundos > 0 ? segundos : 30) * 1000UL;
  for (tentativa = 0; ; tentativa++) {
    unsigned long resta = prazoMs - gasto;
    c = pegarHandle(url);
    if (!c) return NULL;
    curl_setopt(c, OPT_URL, url);
    // ONLY WHEN SOMEONE ASKED. The handle is reused per thread (pegarHandle) and curl_easy_reset clears the options between requests, so
    // leaving the receiver installed here does not spill into the next request of the same thread, but there is also no reason to pay a
    // call per header on every image download.
    if (caca.dst || caca.retry) {
      curl_setopt(c, OPT_HEADERFUNCTION, receberCab);
      curl_setopt(c, OPT_HEADERDATA, &caca);
    }
    curl_setopt(c, OPT_WRITEFUNCTION, receber);
    curl_setopt(c, OPT_WRITEDATA, &b);
    curl_setopt(c, OPT_FOLLOWLOCATION, (long)1);
    opcoesComuns(c, resta);
    ligarVigia(c, &vigia, prazoMs);
    curl_setopt(c, OPT_ACCEPT_ENCODING, "");   // "" = todas as que a lib suporta
    if (cab && slist_append) {
      int k;
      for (k = 0; cab[k]; k++) lista = slist_append(lista, cab[k]);
      if (lista) curl_setopt(c, OPT_HTTPHEADER, lista);
    }
#ifdef NV_TPK40
    // Tizen 4/5 trace (#180): the FIRST request of the process, before and after curl_easy_perform: this is where the 2018-2020 TV died.
    // Only the host goes to the file (rede_url_publica), never the path.
    { static int primeira = 1;
      if (primeira) { char seg[120], m[200];
        primeira = 0;
        snprintf(m, sizeof m, "begin https-1 %s", rede_url_publica(url, seg, sizeof seg));
        nv_tpk40_etapa(m);
        r = curl_perform(c);
        { long http = 0; if (curl_getinfo) curl_getinfo(c, INFO_RESPONSE_CODE, &http);
          snprintf(m, sizeof m, "ok https-1 curl=%d http=%ld", r, http); }
        nv_tpk40_etapa(m);
      } else r = curl_perform(c); }
#else
    r = curl_perform(c);
#endif
    { long novas = -1;
      if (curl_getinfo) curl_getinfo(c, INFO_NUM_CONNECTS, &novas);
      reusada = novas == 0; }
    gasto = redeAgoraMs() - inicio;
    if (tentativa == 0 && r != 0 && valeRepetir(r, &vigia, b.n) &&
        gasto + 1000 < prazoMs) {
      char seg[120];
      printf("[rede] curl %d em %s (conexao %s, %ld bytes, %lu ms): de novo em conexao nova\n",
             r, rede_url_publica(url, seg, sizeof seg), reusada ? "reusada" : "nova",
             (long)b.n, gasto);
      fflush(stdout);
      if (lista) { curl_setopt(c, OPT_HTTPHEADER, (void *)0); if (slist_free) slist_free(lista); lista = NULL; }
      // #382: counts only the final result, but keeps the window of the first failure.
      primeiraMs = (unsigned)(inicio + gasto);
      descartarHandle(c);
      free(b.p);
      b.p = NULL; b.n = b.cap = 0;
      if (etag && tamEtag) etag[0] = 0;
      continue;
    }
    r = tmdbFallback(c, r == 42 && vigia.parou ? 28 : r, url);
    break;
  }
  redeCurlLocal = r;
  anotarErro(r);
  if (redeFinalDst && redeFinalTam && curl_getinfo) {
    char *fim = NULL;
    curl_getinfo(c, INFO_URL_FINAL, &fim);
    snprintf(redeFinalDst, redeFinalTam, "%s", fim ? fim : "");
  }
  // HTTP STATUS, not just the libcurl error code. MEASURED: while browsing the home screen the log had 93 "decode failed" and ZERO
  // "[rede] failure". That is, curl_easy_perform returned 0 (TRANSPORT success) for responses that were not the image. A 404, a 403 or a
  // 429 is a successful transfer for libcurl; whoever has to look at the status is the caller.
  //
  // Without this, the error reached tex_cache without a name, which only saw "short body" and returned 0 silently, and the only symptom was
  // a card without art. The existing image signature there catches a 404 with a LARGE error page; this check catches the rest, and says WHICH
  // code it was.
  //
  // THE EXCEPTION is whoever asked for `status`: for Supabase, a 4xx is not a failure, it is the answer. The body of the 404 says WHICH function
  // or table does not exist (PGRST202 / PGRST205), and that string is what tells "old server" from "wrong parameter". Throwing the body away here
  // would erase the only clue.
  { long http = 0;
    if (curl_getinfo) curl_getinfo(c, INFO_RESPONSE_CODE, &http);
    if (status) *status = (int)http;
    if (http == 401 && aviso401) aviso401(url);
    negcache_nota(url, r, (int)http, (long)time(NULL));
    if (!r && http >= 400 && !status) {
      if (lista) { curl_setopt(c, OPT_HTTPHEADER, (void *)0); if (slist_free) slist_free(lista); }
      soltarHandleDesde(c, r, url, primeiraMs);
      free(b.p);
      { char seg[120];
        printf("[rede] HTTP %ld em %s\n", http, rede_url_publica(url, seg, sizeof seg)); }
      fflush(stdout);
      return NULL;
    } }
  if (lista) { curl_setopt(c, OPT_HTTPHEADER, (void *)0); if (slist_free) slist_free(lista); }
  soltarHandleDesde(c, r, url, primeiraMs);
  // 23 = CURLE_WRITE_ERROR. When there is a ceiling, it is the EXPECTED result: the receiver returns fewer bytes on purpose to cut the connection as
  // soon as it fills. In that case what already came is exactly what was wanted: treating it as a failure would throw away the whole header we
  // just downloaded.
  if (redeCancelouLocal) {
    free(b.p);
    return NULL;
  }
  if (r == 23 && redeLimiteAtual() > 0 && b.n > 0) r = 0;
  // CUT IN THE MIDDLE OF THE 206 (#92): the Real-Debrid CDN answers 206 to a 256 KB Range and closes the connection after 77465 bytes, every time.
  // What came is the true start of the requested piece: it stays, with the code in redeCurlLocal, and whoever set redeParcialOk (trechoUmaVez) asks
  // for the rest. The handle was already discarded above (r != 0), together with the dead connection.
  if ((r == 18 || r == 56) && redeParcialOk && b.n > 0 && status && *status == 206) {
    char seg[120];
    printf("[rede] corte %d em %s (conexao %s, %ld bytes, %lu ms): fica o que veio\n", r,
           rede_url_publica(url, seg, sizeof seg), reusada ? "reusada" : "nova",
           (long)b.n, gasto);
    fflush(stdout);
    redeBytesLocal = (long)b.n;
    if (tam) *tam = (long)b.n;
    return baldeFinal(&b);
  }
  // THE REST OF THE STORY in the log: over which connection it went, how much came back and how long it waited. "failure 28" alone does not separate a
  // dead connection (reused, 0 bytes), a slow network (bytes > 0, whole deadline) and a DNS/connection that did not open (new, 0 bytes). The start of
  // the line stays the same for those who already search for it.
  if (r != 0) { char seg[120]; free(b.p);
    printf("[rede] falha %d em %s (conexao %s, %ld bytes, %lu ms%s)\n", r,
           rede_url_publica(url, seg, sizeof seg), reusada ? "reusada" : "nova",
           (long)b.n, gasto, tentativa ? ", 2a tentativa" : "");
    fflush(stdout);
    return NULL; }
  redeBytesLocal = (long)b.n;
  if (tam) *tam = (long)b.n;
  return baldeFinal(&b);
}

typedef struct { size_t n; int limitado; } UrlSonda;
// CURLINFO_CONTENT_TYPE = CURLINFO_STRING (0x100000) + 18.
#define INFO_CONTENT_TYPE 1048594
static size_t receberSonda(void *dados, size_t tam, size_t qtd, void *u) {
  UrlSonda *s = u;
  size_t bytes;
  (void)dados;
  if (tam && qtd > SIZE_MAX / tam) return 0;
  if (redeCancelLocal && *redeCancelLocal) { redeCancelouLocal = 1; return 0; }
  bytes = tam * qtd;
  if (bytes > 64 - s->n) { s->n = 64; s->limitado = 1; return 0; }
  s->n += bytes;
  return bytes;
}

int rede_url_final_cab(const char *url, int segundos, const char *const *cab,
                       char *dst, unsigned tam, int *status) {
  return rede_url_final_tipo(url, segundos, cab, dst, tam, status, NULL, 0, NULL);
}

int rede_url_final_tipo(const char *url, int segundos, const char *const *cab,
                        char *dst, unsigned tam, int *status,
                        char *mime, unsigned mimeTam, long *corpo) {
  UrlSonda s = {0};
  Vigia vigia;
  void *c, *lista = NULL;
  char *fim = NULL;
  long http = 0;
  unsigned long prazoMs;
  int r, ok, k;
  if (status) *status = 0;
  if (mime && mimeTam) mime[0] = 0;
  if (corpo) *corpo = -1;
  if (dst && tam) dst[0] = 0;
  if (!url || !*url || !dst || !tam || tam > INT_MAX || !abrir() || !curl_getinfo) return 0;
  if (cab && cab[0] && (!slist_append || !slist_free)) return 0;
  c = pegarHandle(url);
  if (!c) return 0;
  curl_setopt(c, OPT_URL, url);
  curl_setopt(c, OPT_WRITEFUNCTION, receberSonda);
  curl_setopt(c, OPT_WRITEDATA, &s);
  curl_setopt(c, OPT_FOLLOWLOCATION, (long)1);
  prazoMs = (unsigned long)(segundos > 0 ? segundos : 20) * 1000UL;
  opcoesComuns(c, prazoMs);
  ligarVigia(c, &vigia, prazoMs);
  // A tiny piece instead of HEAD: several debrid servers answer HEAD with 405 or lie in the redirect, but they honor Range.
  curl_setopt(c, OPT_RANGE, "0-63");
  for (k = 0; cab && cab[k]; k++) {
    void *nova = slist_append(lista, cab[k]);
    if (!nova) { if (lista) slist_free(lista); soltarHandleR(c, 1, url); return 0; }
    lista = nova;
  }
  if (lista) curl_setopt(c, OPT_HTTPHEADER, lista);
  r = performTmdb(c, url);
  curl_getinfo(c, INFO_RESPONSE_CODE, &http);
  curl_getinfo(c, INFO_URL_FINAL, &fim);
  if (status) *status = (int)http;
  if (mime && mimeTam) {
    char *ct = NULL, *pv;
    unsigned k2 = 0;
    curl_getinfo(c, INFO_CONTENT_TYPE, &ct);
    for (pv = ct; pv && *pv && *pv != ';' && k2 + 1 < mimeTam; pv++)
      if (*pv != ' ' && *pv != '\t') mime[k2++] = (char)tolower((unsigned char)*pv);
    mime[k2] = 0;
  }
  // A known full body only in a 200 that ended before our 64 B ceiling.
  if (corpo && http == 200 && !s.limitado && !r) *corpo = (long)s.n;
  // Curl23 only counts when WE cut the body after the ceiling. A body cut by the server (curl18/56) or any other error remains a transport failure.
  ok = (!r || (r == 23 && s.limitado)) && !redeCancelouLocal &&
       http >= 200 && http < 300 && fim && *fim;
  if (ok) ok = nv_media_url_guardar(fim, dst, tam);
  // SAY WHY IT FAILED. The caller (streams.c) only printed "N did not resolve", and "did not resolve" covers very different things: a host that does
  // not exist (6), connection refused (7), timeout (28), TLS (35, 60) and the source server's own HTTP 4xx/5xx. Without separating them, every report of
  // "does not play" becomes guesswork, and that is exactly where this one got stuck.
  if (!ok) {
    char seg[120];
    printf("[rede] url final falhou: curl %d, HTTP %ld em %s\n", r, http,
           rede_url_publica(url, seg, sizeof seg));
    fflush(stdout);
  }
  if (lista) { curl_setopt(c, OPT_HTTPHEADER, (void *)0); slist_free(lista); }
  soltarHandleR(c, r, url);
  return ok;
}

int rede_url_final(const char *url, int segundos, char *dst, unsigned tam) {
  return rede_url_final_cab(url, segundos, NULL, dst, tam, NULL);
}

// WARMING CONNECTIONS (2.0.2): opens DNS + TCP + TLS of each origin ("https://host") with a HEAD to "/", WITHOUT following redirects and without reading
// the body, and leaves the handle parked for the thread that will request those hosts (estacTomar). It never touches a stream path: a HEAD on the root does
// not resolve a link or create a file on the debrid. Calling it from its own thread is disposable (aquecer.c): the thread's handle leaves the key to stay
// in the parking. ms[i] = time of origin i (0 = failed). Returns how many opened.
static size_t descartarCorpo(void *d, size_t t, size_t q, void *u) { (void)d; (void)u; return t * q; }
static int vigiarMorno(void *u, long long a, long long b, long long c, long long d) {
  (void)a; (void)b; (void)c; (void)d;
  return rede_job_estado((RedeJob *)u) != REDE_OK;
}
int rede_aquecer_job(const char *const *origens, int n, unsigned *ms, RedeJob *job) {
  char ok[REDE_ESTAC_HOSTS][96];
  int i, abriu = 0, nok = 0;
  void *c;
  if (!origens || n < 1 || !abrir() || !curl_reset || !curl_getinfo) return 0;
  for (i = 0; i < n; i++) {
    char u[200], h[96];
    unsigned long t0;
    int r;
    if (ms) ms[i] = 0;
    hostDaUrl(origens[i], h, sizeof h);
    if (!h[0] || strlen(h) + 2 > sizeof u) continue;
    snprintf(u, sizeof u, "%s/", h);
    c = pegarHandle(u);
    if (!c) continue;
    curl_setopt(c, OPT_URL, u);
    curl_setopt(c, OPT_NOBODY, (long)1);
    curl_setopt(c, OPT_WRITEFUNCTION, descartarCorpo);
    curl_setopt(c, OPT_FOLLOWLOCATION, (long)0);
    opcoesComuns(c, 4000UL);
    if (rede_job_estado(job) != REDE_OK) { soltarHandleR(c, 42, u); break; }
    if (job) {
      curl_setopt(c, OPT_XFERINFOFUNCTION, vigiarMorno);
      curl_setopt(c, OPT_XFERINFODATA, job);
      curl_setopt(c, OPT_NOPROGRESS, 0L);
    }
    t0 = redeAgoraMs();
    r = performTmdb(c, u);
    curl_setopt(c, OPT_XFERINFOFUNCTION, (void *)0);
    curl_setopt(c, OPT_XFERINFODATA, (void *)0);
    curl_setopt(c, OPT_NOPROGRESS, 1L);
    if (rede_job_estado(job) != REDE_OK) r = 42;
    if (ms) { unsigned long dt = redeAgoraMs() - t0; ms[i] = r ? 0 : (unsigned)(dt ? dt : 1); }
    soltarHandleR(c, r, u);
    if (!r) {
      abriu++;
      if (nok < REDE_ESTAC_HOSTS) snprintf(ok[nok++], 96, "%s", h);
    }
  }
  // The handle, with the connections it opened, leaves this thread and goes to the parking.
  c = pthread_getspecific(handleChave);
  if (c && nok > 0) {
    pthread_setspecific(handleChave, NULL);
    hostsEsquecer();
    estacionar(c, ok, nok);
  }
  return abriu;
}
int rede_aquecer_lote(const char *const *origens, int n, unsigned *ms) {
  return rede_aquecer_job(origens, n, ms, NULL);
}

char *rede_postar(const char *url, int segundos, const char *const *cab,
                  const char *corpo) {
  return rede_postar_st(url, segundos, cab, corpo, NULL);
}

// DELETE via CUSTOMREQUEST, not via OPT_POST: Trakt removes an item from the resume bar only via DELETE /sync/playback/:id. See trakt_playback_remover.
char *rede_apagar(const char *url, int segundos, const char *const *cab,
                  int *status) {
  Balde b = {0};
  void *c, *lista = NULL;
  int r;
  if (status) *status = 0;
  if (!url || !*url || !abrir()) return NULL;
  c = pegarHandle(url);
  if (!c) return NULL;
  curl_setopt(c, OPT_URL, url);
  curl_setopt(c, OPT_WRITEFUNCTION, receber);
  curl_setopt(c, OPT_WRITEDATA, &b);
  opcoesComuns(c, (unsigned long)(segundos > 0 ? segundos : 20) * 1000UL);
  curl_setopt(c, OPT_CUSTOMREQUEST, "DELETE");
  if (slist_append) {
    int k;
    for (k = 0; cab && cab[k]; k++) lista = slist_append(lista, cab[k]);
    if (lista) curl_setopt(c, OPT_HTTPHEADER, lista);
  }
  r = performTmdb(c, url);
  { long h = 0;
    if (!r && curl_getinfo) curl_getinfo(c, INFO_RESPONSE_CODE, &h);
    if (status) *status = (int)h;
    if (h == 401 && aviso401) aviso401(url); }
  if (lista) { curl_setopt(c, OPT_HTTPHEADER, (void *)0); if (slist_free) slist_free(lista); }
  soltarHandleR(c, r, url);
  if (r != 0) { free(b.p); return NULL; }
  // 204 with no body is the NORMAL response to an accepted DELETE: returning NULL there would make the caller read success as a transport failure.
  if (!b.p) return strdup("");
  return baldeFinal(&b);
}


// STREAMED GET (TV guide, M4/M9): the body goes in pieces to `cb` and nothing stays in memory. That is what lets an XMLTV of hundreds of MB or an M3U of
// 20 thousand channels pass on a 1.5 GB TV. See rede.h.
typedef struct {
  int (*cb)(const char *, size_t, void *);
  void *u;
  long long n, max;
  int cortou, limitou;
} Fluxo;
static size_t receberFluxo(void *dados, size_t tam, size_t qtd, void *u) {
  Fluxo *f = u;
  size_t bytes;
  if (tam && qtd > SIZE_MAX / tam) return 0;
  bytes = tam * qtd;
  if (redeCancelLocal && *redeCancelLocal) { redeCancelouLocal = 1; return 0; }
  if (f->max > 0 && f->n + (long long)bytes > f->max) { f->limitou = 1; return 0; }
  f->n += (long long)bytes;
  if (bytes && !f->cb((const char *)dados, bytes, f->u)) { f->cortou = 1; return 0; }
  return bytes;
}
int rede_baixar_fluxo(const char *url, int segundos, const char *const *cab,
                      int (*cb)(const char *dados, size_t n, void *u), void *u,
                      long long maxBytes, int *status, long long *bytes) {
  Fluxo f;
  Vigia vigia;
  void *c, *lista = NULL;
  unsigned long prazoMs;
  long http = 0;
  int r;
  if (status) *status = 0;
  if (bytes) *bytes = 0;
  if (!url || !*url || !cb || !abrir()) return 0;
  memset(&f, 0, sizeof f);
  f.cb = cb; f.u = u; f.max = maxBytes;
  c = pegarHandle(url);
  if (!c) return 0;
  curl_setopt(c, OPT_URL, url);
  curl_setopt(c, OPT_WRITEFUNCTION, receberFluxo);
  curl_setopt(c, OPT_WRITEDATA, &f);
  curl_setopt(c, OPT_FOLLOWLOCATION, (long)1);
  prazoMs = (unsigned long)(segundos > 0 ? segundos : 60) * 1000UL;
  opcoesComuns(c, prazoMs);
  ligarVigia(c, &vigia, prazoMs);
  curl_setopt(c, OPT_ACCEPT_ENCODING, "");
  if (cab && slist_append) {
    int k;
    for (k = 0; cab[k]; k++) lista = slist_append(lista, cab[k]);
    if (lista) curl_setopt(c, OPT_HTTPHEADER, lista);
  }
  r = curl_perform(c);
  if (r == 42 && vigia.parou) r = 28;
  if (curl_getinfo) curl_getinfo(c, INFO_RESPONSE_CODE, &http);
  if (status) *status = (int)http;
  if (bytes) *bytes = f.n;
  redeCurlLocal = r;
  anotarErro(r);
  if (lista) { curl_setopt(c, OPT_HTTPHEADER, (void *)0); if (slist_free) slist_free(lista); }
  soltarHandleR(c, r, url);
  if (r == 23 && f.cortou) r = 0;            // o cb cortou de proposito
  if (r != 0 || http < 200 || http >= 300) {
    char seg[120];
    printf("[rede] fluxo: curl %d, HTTP %ld, %lld bytes em %s%s\n", r, http, f.n,
           rede_url_publica(url, seg, sizeof seg), f.limitou ? " (teto)" : "");
    fflush(stdout);
    return 0;
  }
  return 1;
}

// Set once at startup before OAuth/WebSocket workers begin.
void rede_discord_ca(const char *caminho) {
  snprintf(discordCa, sizeof discordCa, "%s", caminho ? caminho : "");
}
#define OPT_CAINFO 10065

static char *postarNativo(const char *url, int segundos, const char *const *cab,
                          const char *corpo, int *status, int seguro, int *retryAfter,
                          const char *verbo) {
  Balde b = {0};
  CacaCab respostaCab = { NULL, 0, retryAfter };
  if (retryAfter) *retryAfter = 0;
  void *c, *lista = NULL;
  int r;
  if (status) *status = 0;
  redeCurlLocal = 0;
  anotarErro(0);
  if (!url || !*url) { anotarErro(3); return NULL; }
  if (!abrir()) { anotarErro(2); return NULL; }
  c = seguro ? curl_init() : pegarHandle(url);
  if (!c) { anotarErro(27); return NULL; }
  curl_setopt(c, OPT_URL, url);
  curl_setopt(c, OPT_WRITEFUNCTION, receber);
  curl_setopt(c, OPT_WRITEDATA, &b);
  opcoesComuns(c, (unsigned long)(segundos > 0 ? segundos : 20) * 1000UL);
  if (seguro) {
    // OAuth credentials require authenticated TLS and never follow redirects.
    curl_setopt(c, OPT_SSL_VERIFYPEER, (long)1);
    curl_setopt(c, OPT_SSL_VERIFYHOST, (long)2);
    if (discordCa[0]) curl_setopt(c, OPT_CAINFO, discordCa);
    curl_setopt(c, OPT_FOLLOWLOCATION, (long)0);
  }
  if (retryAfter) {
    curl_setopt(c, OPT_HEADERFUNCTION, receberCab);
    curl_setopt(c, OPT_HEADERDATA, &respostaCab);
  }
  curl_setopt(c, OPT_POST, (long)1);
  curl_setopt(c, OPT_POSTFIELDS, corpo ? corpo : "");
  if (verbo) curl_setopt(c, OPT_CUSTOMREQUEST, verbo);
  if (slist_append) {
    int k;
    // JSON is the default (Supabase, Trakt); whoever sends their own Content-Type (Real-Debrid wants form-urlencoded) does not get a second one.
    { int temCt = 0;
      for (k = 0; cab && cab[k]; k++) if (!strncasecmp(cab[k], "Content-Type:", 13)) temCt = 1;
      if (!temCt) lista = slist_append(lista, "Content-Type: application/json"); }
    for (k = 0; cab && cab[k]; k++) lista = slist_append(lista, cab[k]);
    if (lista) curl_setopt(c, OPT_HTTPHEADER, lista);
  }
  r = performTmdb(c, url);
  redeCurlLocal = r;
  anotarErro(r);
  if (r != 0) { char seg[120];
    printf("[rede] POST falhou em %s: %s\n", rede_url_publica(url, seg, sizeof seg), redeErroTxt);
    fflush(stdout); }
  // The code comes out BEFORE the cleanup: after it the handle no longer exists.
  { long codigo = 0;
    if (!r && curl_getinfo) curl_getinfo(c, INFO_RESPONSE_CODE, &codigo);
    if (status) *status = (int)codigo;
    if (codigo == 401 && aviso401) aviso401(url); }
  if (lista) { curl_setopt(c, OPT_HTTPHEADER, (void *)0); if (slist_free) slist_free(lista); }
  if (seguro) curl_cleanup(c); else soltarHandleR(c, r, url);
  // TRANSPORT failure (r != 0) still returns NULL: then there was no response at all. The body of a 4xx, on the other hand, is returned: that is where
  // PostgREST explains what is missing.
  if (r != 0) { free(b.p); return NULL; }
  return b.p ? baldeFinal(&b) : strdup("");
}

char *rede_postar_st(const char *url, int segundos, const char *const *cab,
                     const char *corpo, int *status) {
  return rede_postar_st_retry(url, segundos, cab, corpo, status, NULL);
}

// POST and PUT of JSON: the same route (Android: libcurl first, HttpURLConnection if it did not answer). `verbo` NULL = POST.
static char *enviarNativo(const char *verbo, const char *url, int segundos, const char *const *cab,
                          const char *corpo, int *status, int *retryAfter) {
#ifdef NV_ANDROID
  const char *v = verbo ? verbo : "POST";
  char *r;
  int st = 0;
  if (retryAfter) *retryAfter = 0;
  if (!url || !*url) { if (status) *status = 0; return NULL; }
  if (androidPrimeiro()) {   // local st: with status NULL the 4xx also comes back with the body, as in curl
    r = viaAndroid(v, url, segundos, cab, corpo ? corpo : "", &st, NULL, retryAfter, "libcurl fora");
    if (status) *status = st;
    return r;
  }
  r = postarNativo(url, segundos, cab, corpo, &st, 0, retryAfter, verbo);
  if (status) *status = st;
  if (!r && st == 0) {
    r = androidDepois(v, url, segundos, cab, corpo ? corpo : "", &st, retryAfter);
    if (status) *status = st;
  }
  return r;
#else
  return postarNativo(url, segundos, cab, corpo, status, 0, retryAfter, verbo);
#endif
}

char *rede_postar_st_retry(const char *url, int segundos, const char *const *cab,
                           const char *corpo, int *status, int *retryAfter) {
  return enviarNativo(NULL, url, segundos, cab, corpo, status, retryAfter);
}

// PUT of JSON. It exists for TorBox, which edits an item (airlocked) only via PUT.
char *rede_colocar_st(const char *url, int segundos, const char *const *cab,
                      const char *corpo, int *status) {
  return enviarNativo("PUT", url, segundos, cab, corpo, status, NULL);
}

char *rede_postar_seguro_st(const char *url, int segundos, const char *const *cab,
                            const char *corpo, int *status) {
  if (status) *status = 0;
  if (!url || strncmp(url, "https://", 8)) return NULL;
  return postarNativo(url, segundos, cab, corpo, status, 1, NULL, NULL);
}

// ------------------------------------------------------------ THROUGHPUT (curl)
//
// See rede_medir_vazao in rede.h. A receiver that COUNTS and discards, with a bucket of bytes per second since the first byte of the body. The cut
// (full window, byte ceiling, cancellation) is deliberate: the receiver returns 0 and libcurl aborts with 23 (or 42 from the watch), and the handle
// leaves the cache as in every cut (soltarHandleR with r != 0): a connection aborted in the middle of a gigabyte body is never reused.
#define VAZ_SEG_BALDES 64
#define VAZ_ESPERA_PADRAO_MS 8000UL
static unsigned long vazEsperaMs = VAZ_ESPERA_PADRAO_MS;
void rede_vazao_espera(unsigned long ms) { vazEsperaMs = ms ? ms : VAZ_ESPERA_PADRAO_MS; }
typedef struct {
  unsigned long pedido, t0, janelaMs, espera, ultimo;
  long long bytes, maxBytes;
  long long balde[VAZ_SEG_BALDES];
  int status, porJanela, porTeto, cancelou, porEspera;
  volatile int *cancel;
} Contador;

// Status line of EACH response ("HTTP/1.1 302", then "HTTP/1.1 206"): the last one counts. The body of a 4xx/5xx is not a measurement of anything.
static size_t contadorCab(void *dados, size_t tam, size_t qtd, void *u) {
  Contador *c = (Contador *)u;
  const char *s = (const char *)dados;
  size_t b = tam * qtd;
  if (b > 9 && !strncmp(s, "HTTP/", 5)) {
    const char *p = memchr(s, ' ', b);
    if (p) c->status = atoi(p + 1);
  }
  return b;
}

static size_t contadorCorpo(void *dados, size_t tam, size_t qtd, void *u) {
  Contador *c = (Contador *)u;
  size_t b = tam * qtd;
  unsigned long agora = redeAgoraMs(), el;
  (void)dados;
  if (c->status >= 400) return 0;
  if (c->cancel && *c->cancel) { c->cancelou = 1; return 0; }
  if (!c->t0) c->t0 = agora;
  el = agora - c->t0;
  if (el >= c->janelaMs) { c->porJanela = 1; return 0; }
  if (el / 1000UL < VAZ_SEG_BALDES) c->balde[el / 1000UL] += (long long)b;
  c->bytes += (long long)b;
  c->ultimo = agora;
  if (c->maxBytes > 0 && c->bytes >= c->maxBytes) { c->porTeto = 1; return 0; }
  return b;
}

// Called ~1x/s even without a byte: this is what closes the window of a STALLED body.
static int contadorVigia(void *u, long long dt, long long dn, long long ut, long long un) {
  Contador *c = (Contador *)u;
  (void)dt; (void)dn; (void)ut; (void)un;
  if (c->cancel && *c->cancel) { c->cancelou = 1; return 1; }
  if (c->t0 && redeAgoraMs() - c->t0 >= c->janelaMs) { c->porJanela = 1; return 1; }
  // No body byte within the deadline: the source is stalled, it gives up.
  if (!c->t0 && c->espera && redeAgoraMs() - c->pedido >= c->espera) { c->porEspera = 1; return 1; }
  return 0;
}

#ifdef NV_ANDROID
static int medirUma(const char *url, const char *const *cab, int segundos,
                    long inicio, long long maxBytes, volatile int *cancelado,
                    int *kbps, int nMax, RedeVazao *res,
                    char *final, unsigned tamFinal);
// ANDROID: the player downloads a progressive file over VAZ_ANDROID_CONEXOES connections at the same time (ParaleloDataSource.kt), because Android limits
// the TCP window of each one (~20 Mbps at 250 ms from the debrid on the TCL Smart TV Pro, 30/09/2026). The measurement has to be done the SAME way, otherwise
// it says "up to 9 GB" for someone playing 40 GB non-stop: the connections read distant pieces of the same file and the per-second buckets add up.
// The result, status and final URL are those of the first one.
#define VAZ_ANDROID_CONEXOES 4
#define VAZ_ANDROID_SALTO (256L * 1024L * 1024L)
typedef struct {
  const char *url; const char *const *cab; int segundos; long inicio;
  long long maxBytes; volatile int *cancelado;
  int kbps[VAZ_SEG_BALDES]; int n; RedeVazao res;
} VazExtra;
static void *vazExtraFio(void *a) {
  VazExtra *x = (VazExtra *)a;
  x->n = medirUma(x->url, x->cab, x->segundos, x->inicio, x->maxBytes, x->cancelado,
                  x->kbps, VAZ_SEG_BALDES, &x->res, NULL, 0);
  return NULL;
}
int rede_medir_vazao(const char *url, const char *const *cab, int segundos,
                     long inicio, long long maxBytes, volatile int *cancelado,
                     int *kbps, int nMax, RedeVazao *res,
                     char *final, unsigned tamFinal) {
  VazExtra ex[VAZ_ANDROID_CONEXOES - 1];
  pthread_t fio[VAZ_ANDROID_CONEXOES - 1];
  int vivo[VAZ_ANDROID_CONEXOES - 1];
  int k, i, n;
  for (k = 0; k < VAZ_ANDROID_CONEXOES - 1; k++) {
    memset(&ex[k], 0, sizeof ex[k]);
    ex[k].url = url; ex[k].cab = cab; ex[k].segundos = segundos;
    ex[k].inicio = inicio + (long)(k + 1) * VAZ_ANDROID_SALTO;
    ex[k].maxBytes = maxBytes; ex[k].cancelado = cancelado;
    vivo[k] = pthread_create(&fio[k], NULL, vazExtraFio, &ex[k]) == 0;
  }
  n = medirUma(url, cab, segundos, inicio, maxBytes, cancelado, kbps, nMax, res, final, tamFinal);
  for (k = 0; k < VAZ_ANDROID_CONEXOES - 1; k++) {
    if (!vivo[k]) continue;
    pthread_join(fio[k], NULL);
    // A file smaller than the jump (416) or a piece that failed: it simply does not add.
    if (ex[k].n <= 0 || !kbps) continue;
    for (i = 0; i < ex[k].n && i < nMax; i++) {
      kbps[i] += ex[k].kbps[i];
      if (i >= n) n = i + 1;
    }
    if (res) res->bytes += ex[k].res.bytes;
  }
  return n;
}
static int medirUma(const char *url, const char *const *cab, int segundos,
                    long inicio, long long maxBytes, volatile int *cancelado,
                    int *kbps, int nMax, RedeVazao *res,
                    char *final, unsigned tamFinal) {
#else
int rede_medir_vazao(const char *url, const char *const *cab, int segundos,
                     long inicio, long long maxBytes, volatile int *cancelado,
                     int *kbps, int nMax, RedeVazao *res,
                     char *final, unsigned tamFinal) {
#endif
  static const Contador vazio;
  Contador ct = vazio;
  char faixa[40];
  void *c, *lista = NULL;
  int r, k, nSeg = 0;
  unsigned long el = 0;
  if (res) memset(res, 0, sizeof *res);
  if (final && tamFinal) final[0] = 0;
  if (!url || !*url || !abrir()) { if (res) res->erro = 2; return 0; }
  if (segundos < 1) segundos = 1;
  ct.janelaMs = (unsigned long)segundos * 1000UL;
  ct.maxBytes = maxBytes;
  ct.cancel = cancelado;
  ct.pedido = redeAgoraMs();
  ct.espera = vazEsperaMs;
  c = pegarHandle(url);
  if (!c) { if (res) res->erro = 2; return 0; }
  curl_setopt(c, OPT_URL, url);
  curl_setopt(c, OPT_WRITEFUNCTION, contadorCorpo);
  curl_setopt(c, OPT_WRITEDATA, &ct);
  curl_setopt(c, OPT_HEADERFUNCTION, contadorCab);
  curl_setopt(c, OPT_HEADERDATA, &ct);
  curl_setopt(c, OPT_FOLLOWLOCATION, (long)1);
  // Deadline: the window plus the deadline of the 1st byte (8 s, or the one from rede_vazao_espera) for DNS, TLS, redirects and the first byte. The
  // conexaoMs of opcoesComuns stays at the 10 s ceiling.
  opcoesComuns(c, ct.janelaMs + vazEsperaMs);
  curl_setopt(c, OPT_XFERINFOFUNCTION, contadorVigia);
  curl_setopt(c, OPT_XFERINFODATA, &ct);
  curl_setopt(c, OPT_NOPROGRESS, (long)0);
  // No ACCEPT_ENCODING: the throughput that matters is that of the file as the player receives it, with no CDN gzip in the middle.
  if (inicio > 0) {
    snprintf(faixa, sizeof faixa, "%ld-", inicio);
    curl_setopt(c, OPT_RANGE, faixa);
  }
  if (cab && slist_append) {
    for (k = 0; cab[k]; k++) lista = slist_append(lista, cab[k]);
    if (lista) curl_setopt(c, OPT_HTTPHEADER, lista);
  }
  r = performTmdb(c, url);
  { long http = 0;
    if (curl_getinfo) curl_getinfo(c, INFO_RESPONSE_CODE, &http);
    if (http > 0) ct.status = (int)http; }
  if (final && tamFinal && curl_getinfo) {
    char *fim = NULL;
    curl_getinfo(c, INFO_URL_FINAL, &fim);
    snprintf(final, tamFinal, "%s", fim ? fim : "");
  }
  if (lista) { curl_setopt(c, OPT_HTTPHEADER, (void *)0); if (slist_free) slist_free(lista); }
  soltarHandleR(c, r, url);
  // A deliberate cut is not an error; an exceeded deadline or a file that ended with bytes in hand is not one either (the measurement is what came up to there).
  if (ct.porJanela || ct.porTeto || ((r == 28 || r == 18) && ct.bytes > 0)) r = 0;
  if (ct.t0) el = ct.porJanela ? ct.janelaMs : (ct.ultimo ? ct.ultimo : ct.t0) - ct.t0;
  if (kbps && nMax > 0 && ct.bytes > 0 && !ct.cancelou && ct.status < 400 && r == 0) {
    nSeg = (int)(el / 1000UL);
    if (nSeg > nMax) nSeg = nMax;
    if (nSeg > VAZ_SEG_BALDES) nSeg = VAZ_SEG_BALDES;
    for (k = 0; k < nSeg; k++) kbps[k] = (int)(ct.balde[k] * 8 / 1000);
    if (nSeg == 0) {
      // Less than 1 s of body: a single sample, by the average rate of what came.
      kbps[0] = (int)(ct.bytes * 8 / (long long)(el > 0 ? el : 1));
      nSeg = 1;
    }
  }
  if (res) {
    res->status = ct.status;
    res->erro = ct.cancelou ? 0 : r;
    res->bytes = ct.bytes;
    res->ms = el;
    res->esperaMs = ct.t0 ? ct.t0 - ct.pedido : 0;
    res->cancelado = ct.cancelou;
  }
  return nSeg;
}


// ------------------------------------------------------------ RAW TLS (curl)
//
// See rede_tls_abrir in rede.h. CONNECT_ONLY makes libcurl resolve, connect and negotiate TLS and STOP: no HTTP byte goes out. From then on the thread
// talks through curl_easy_send/recv, which encrypt and decrypt. The handle is its own and never goes to the pegarHandle cache: a websocket connection is
// not reusable.
#define OPT_CONNECT_ONLY      141
#define OPT_HTTP_VERSION       84
// CURLINFO_LASTSOCKET = CURLINFO_LONG + 29. ACTIVESOCKET (7.45+) would be the right one, but LASTSOCKET exists in every version these TVs carry and returns
// the same descriptor when there is only one connection, which is the case of a CONNECT_ONLY handle.
#define INFO_LASTSOCKET  2097181
#define CURLE_AGAIN_ 81

#include <sys/select.h>

struct RedeTls { void *c; int fd; };

static int tlsEsperar(int fd, int escrever, int ms) {
  fd_set f;
  struct timeval tv;
  if (fd < 0 || fd >= FD_SETSIZE) return -1;
  FD_ZERO(&f);
  FD_SET(fd, &f);
  tv.tv_sec = ms / 1000;
  tv.tv_usec = (ms % 1000) * 1000;
  return select(fd + 1, escrever ? NULL : &f, escrever ? &f : NULL, NULL, &tv);
}

RedeTls *rede_tls_abrir(const char *url, int segundos) {
  RedeTls *t;
  void *c;
  long fd = -1;
  int r;
  if (!url || !*url || !abrir() || !curl_send || !curl_recv) return NULL;
  c = curl_init();
  if (!c) return NULL;
  curl_setopt(c, OPT_URL, url);
  curl_setopt(c, OPT_CONNECT_ONLY, (long)1);
  // HTTP/1.1 in ALPN. Without this, a libcurl with nghttp2 (the Mac one, the Android one) negotiates h2 with the server, and the websocket handshake (HTTP/1.1 text)
  // arrives on an HTTP/2 channel: the server closes it without a response. MEASURED on the Mac against gateway.discord.gg. The TVs' 7.53.1 has no h2, but the option
  // is harmless there.
  curl_setopt(c, OPT_HTTP_VERSION, (long)2 /* CURL_HTTP_VERSION_1_1 */);
  curl_setopt(c, OPT_CONNECTTIMEOUT_MS, (long)(segundos > 0 ? segundos : 15) * 1000L);
  curl_setopt(c, OPT_NOSIGNAL, (long)1);
  curl_setopt(c, OPT_TCP_KEEPALIVE, (long)1);
  curl_setopt(c, OPT_TCP_KEEPIDLE, (long)15);
  curl_setopt(c, OPT_TCP_KEEPINTVL, (long)5);
  // Presence sends OAuth credentials: fail closed if the CA store is stale.
  curl_setopt(c, OPT_SSL_VERIFYPEER, (long)1);
  curl_setopt(c, OPT_SSL_VERIFYHOST, (long)2);
  if (discordCa[0]) curl_setopt(c, OPT_CAINFO, discordCa);
  r = performTmdb(c, url);
  if (r == 0 && curl_getinfo) curl_getinfo(c, INFO_LASTSOCKET, &fd);
  if (r != 0 || fd < 0) {
    printf("[rede] tls: falhou (curl %d)\n", r);
    curl_cleanup(c);
    return NULL;
  }
  t = (RedeTls *)calloc(1, sizeof *t);
  if (!t) { curl_cleanup(c); return NULL; }
  t->c = c;
  t->fd = (int)fd;
  return t;
}

int rede_tls_tentar_enviar(RedeTls *t, const void *buf, size_t n, size_t *foi) {
  int r;
  if (foi) *foi = 0;
  if (!t || !foi) return -1;
  r = curl_send(t->c, buf, n, foi);
  if (r == CURLE_AGAIN_) { *foi = 0; return 0; }
  return r == 0 ? 0 : -1;
}

int rede_tls_enviar(RedeTls *t, const void *buf, size_t n) {
  const unsigned char *p = (const unsigned char *)buf;
  int voltas = 0;
  if (!t) return -1;
  while (n > 0) {
    size_t foi = 0;
    int r = curl_send(t->c, p, n, &foi);
    if (r == CURLE_AGAIN_) {
      // Full socket: waits up to 10 s in total. The presence websocket sends frames of hundreds of bytes; this only happens with the network stalled.
      if (++voltas > 100 || tlsEsperar(t->fd, 1, 100) < 0) return -1;
      continue;
    }
    if (r != 0) return -1;
    p += foi;
    n -= foi;
  }
  return 0;
}

int rede_tls_receber(RedeTls *t, void *buf, size_t n, int esperaMs) {
  size_t veio = 0;
  int r;
  if (!t) return -1;
  // recv BEFORE the select: TLS may already have decrypted bytes in its buffer, and the socket would not report anything.
  r = curl_recv(t->c, buf, n, &veio);
  if (r == CURLE_AGAIN_ && esperaMs > 0) {
    if (tlsEsperar(t->fd, 0, esperaMs) <= 0) return 0;
    r = curl_recv(t->c, buf, n, &veio);
  }
  if (r == CURLE_AGAIN_) return 0;
  if (r != 0) return -1;
  return veio > 0 ? (int)veio : -1;   // 0 bytes com r == 0 = o outro lado fechou
}

void rede_tls_fechar(RedeTls *t) {
  if (!t) return;
  curl_cleanup(t->c);
  free(t);
}


/* One response, bounded independently of the generic download TLS state. */
typedef struct {
  Balde body;
  int status, valid, overflow, range_headers;
  int64_t start, end, total, requested, limit;
  volatile int *cancel, *urgent;
  uint64_t progress_ms;
  long long progress_bytes;
  unsigned idle_ms;
  int *stalled;
} DtsRange;
/* Reject values outside int64_t instead of relying on overflowing scanf. */
static int dtsRangeNumber(const char **text, int64_t *value) {
  const char *p = *text;
  int64_t n = 0;
  if (*p < '0' || *p > '9') return 0;
  while (*p >= '0' && *p <= '9') {
    int digit = *p++ - '0';
    if (n > (INT64_MAX - digit) / 10) return 0;
    n = n * 10 + digit;
  }
  *text = p; *value = n;
  return 1;
}
/* Credential stripping must compare complete origins, never truncations. */
static int dtsRangeOrigin(const char *url, char *origin, size_t capacity) {
  const char *authority = strstr(url, "://");
  size_t n;
  if (!authority) return 0;
  authority += 3;
  n = (size_t)(authority - url) + strcspn(authority, "/?#");
  if (n >= capacity) return 0;
  memcpy(origin, url, n); origin[n] = 0;
  return 1;
}
static size_t dtsRangeHeader(void *data, size_t size, size_t count, void *user) {
  DtsRange *r = user;
  size_t n;
  const char *p = data;
  char line[192];
  if (size && count > SIZE_MAX / size) return 0;
  n = size * count;
  if (n > 5 && !strncasecmp(p, "HTTP/", 5)) {
    const char *space = memchr(p, ' ', n);
    r->status = space ? atoi(space + 1) : 0;
    r->valid = 0; r->total = -1; r->range_headers = 0;
  } else if (n > 14 && !strncasecmp(p, "Content-Range:", 14)) {
    int64_t lo, hi, total = -1;
    const char *value;
    if (++r->range_headers > 1 || n >= sizeof line) return 0;
    memcpy(line, p + 14, n - 14); line[n - 14] = 0;
    value = line;
    while (*value == ' ' || *value == '\t') value++;
    if (strncasecmp(value, "bytes ", 6)) return n;
    value += 6;
    if (!dtsRangeNumber(&value, &lo) || *value != '-') return n;
    value++;
    if (!dtsRangeNumber(&value, &hi) || *value != '/' || hi < lo) return n;
    value++;
    if (*value == '*') value++;
    else if (!dtsRangeNumber(&value, &total) || total <= hi) return n;
    while (*value == ' ' || *value == '\t' || *value == '\r' || *value == '\n') value++;
    if (*value) return n;
    r->start = lo; r->end = hi; r->total = total; r->valid = 1;
  }
  return n;
}
static size_t dtsRangeBody(void *data, size_t size, size_t count, void *user) {
  DtsRange *r = user;
  size_t n;
  char *next;
  if (size && count > SIZE_MAX / size) return 0;
  n = size * count;
  if (r->cancel && __atomic_load_n(r->cancel, __ATOMIC_RELAXED)) return 0;
  if (r->status >= 300 && r->status < 400) return n;
  if (r->status != 206 || !r->valid || r->start != r->requested ||
      r->end - r->start >= r->limit || n > (size_t)r->limit - r->body.n) {
    r->overflow = 1; return 0;
  }
  if (r->body.n + n + 1 > r->body.cap) {
    size_t cap = r->body.cap ? r->body.cap : 4096;
    while (cap < r->body.n + n + 1) cap *= 2;
    if (cap > (size_t)r->limit + 1) cap = (size_t)r->limit + 1;
    next = realloc(r->body.p, cap);
    if (!next) return 0;
    r->body.p = next; r->body.cap = cap;
  }
  if (n) memcpy(r->body.p + r->body.n, data, n);
  r->body.n += n;
  if (r->body.p) r->body.p[r->body.n] = 0;
  return n;
}
static int dtsRangeProgress(void *user, long long dt, long long dn,
                            long long ut, long long un) {
  DtsRange *r = user;
  (void)dt; (void)ut; (void)un;
  if(r->cancel && __atomic_load_n(r->cancel,__ATOMIC_RELAXED)) return 1;
  uint64_t now=pedidoAgoraMs();
  if(dn!=r->progress_bytes) { r->progress_bytes=dn; r->progress_ms=now; }
  if(r->urgent && r->idle_ms && now>=r->progress_ms &&
     now-r->progress_ms>=r->idle_ms && __atomic_load_n(r->urgent,__ATOMIC_RELAXED)) {
    if(r->stalled) *r->stalled=1;
    printf("[range-stall] start=%lld idleMs=%llu got=%llu\n",(long long)r->requested,
           (unsigned long long)(now-r->progress_ms),(unsigned long long)r->body.n);
    fflush(stdout); return 1;
  }
  return 0;
}
char *rede_range_headers(const char *raw, int public_only) {
  char *copy, *line, *ctx = NULL;
  size_t used = 0;
  if (!raw) raw = "";
  char *out = malloc(strlen(raw) + 2);
  if (!out) return NULL;
  copy = strdup(raw);
  if (!copy) { free(out); return NULL; }
  for (line = strtok_r(copy, "\n", &ctx); line; line = strtok_r(NULL, "\n", &ctx)) {
    char *colon = strchr(line, ':');
    size_t n = strlen(line), key;
    if (n && line[n - 1] == '\r') line[--n] = 0;
    if (!colon || strchr(line, '\r')) continue;
    key = (size_t)(colon - line);
    if ((key == 5 && !strncasecmp(line, "range", key)) ||
        (key == 15 && !strncasecmp(line, "accept-encoding", key))) continue;
    if (public_only && !((key == 7 && !strncasecmp(line, "referer", key)) ||
                        (key == 10 && !strncasecmp(line, "user-agent", key)) ||
                        (key == 6 && !strncasecmp(line, "origin", key)))) continue;
    memcpy(out + used, line, n); used += n; out[used++] = '\n';
  }
  out[used] = 0;
  free(copy);
  return out;
}
static void *dtsRangeHeaders(const char *raw, int public_only) {
  void *list = NULL;
  char *copy = rede_range_headers(raw, public_only), *ctx = NULL;
  if (!copy) return NULL;
  if (slist_append) for (char *line = strtok_r(copy, "\n", &ctx); line; line = strtok_r(NULL, "\n", &ctx))
    list = slist_append(list, line);
  free(copy);
  return list;
}
/* `final` (8192 bytes, optional) receives the address that answered 206 when
 * at least one redirect was followed, "" otherwise; `cross` says whether that
 * address is on another origin (credential headers were NOT sent to it). */
char *rede_baixar_trecho64_vigiado(const char *url, const char *headers,
                              int64_t start, int64_t end, long *size,
                              int64_t *total, int *status,
                              volatile int *cancelled, char *final, int *cross,
                              volatile int *urgent,unsigned idle_ms,int *stalled) {
  char current[8192], range[64], origin[128];
  int hop, public_only = 0, downgraded = 0;
  if(stalled) *stalled=0;
  if (size) *size = 0;
  if (total) *total = -1;
  if (status) *status = 0;
  if (final) final[0] = 0;
  if (cross) *cross = 0;
  if (!url || strlen(url) >= sizeof current || start < 0 || end < start ||
      end - start >= 4 * 1024 * 1024 || !abrir()) return NULL;
  if (strncmp(url, "http://", 7) && strncmp(url, "https://", 8)) return NULL;
  snprintf(current, sizeof current, "%s", url);
  if (!dtsRangeOrigin(url, origin, sizeof origin)) return NULL;
  snprintf(range, sizeof range, "%lld-%lld", (long long)start, (long long)end);
  for (hop = 0; hop < 6; hop++) {
    DtsRange r;
    void *c, *list;
    int result;
    long http = 0;
    char redirected[8192] = "", *next = NULL;
    if (cancelled && __atomic_load_n(cancelled, __ATOMIC_RELAXED)) return NULL;
    memset(&r, 0, sizeof r);
    r.requested = start; r.limit = end - start + 1; r.total = -1; r.cancel = cancelled;
    r.urgent=urgent; r.idle_ms=idle_ms; r.stalled=stalled; r.progress_ms=pedidoAgoraMs();
    c = pegarHandle(current);
    if (!c) return NULL;
    opcoesComuns(c, 15000);
    /* DTS requests may carry provider credentials: always authenticate TLS,
     * independent of the legacy generic download defaults. */
    curl_setopt(c, OPT_SSL_VERIFYPEER, (long)1);
    curl_setopt(c, OPT_SSL_VERIFYHOST, (long)2);
    if (discordCa[0]) curl_setopt(c, OPT_CAINFO, discordCa);
    curl_setopt(c, OPT_URL, current);
    curl_setopt(c, OPT_RANGE, range);
    curl_setopt(c, OPT_FOLLOWLOCATION, (long)0);
    curl_setopt(c, OPT_WRITEFUNCTION, dtsRangeBody);
    curl_setopt(c, OPT_WRITEDATA, &r);
    curl_setopt(c, OPT_HEADERFUNCTION, dtsRangeHeader);
    curl_setopt(c, OPT_HEADERDATA, &r);
    curl_setopt(c, OPT_XFERINFOFUNCTION, dtsRangeProgress);
    curl_setopt(c, OPT_XFERINFODATA, &r);
    curl_setopt(c, OPT_NOPROGRESS, (long)0);
    list = downgraded ? NULL : dtsRangeHeaders(headers, public_only);
    if (list) curl_setopt(c, OPT_HTTPHEADER, list);
    result = performTmdb(c, url);
    if (curl_getinfo) {
      curl_getinfo(c, INFO_RESPONSE_CODE, &http);
      /* CURLINFO_REDIRECT_URL resolves relative Location without following it. */
      curl_getinfo(c, 1048607, &next);
      if (next && strlen(next) < sizeof redirected)
        snprintf(redirected, sizeof redirected, "%s", next);
    }
    if (status) *status = (int)http;
    if (list && slist_free) slist_free(list);
    soltarHandleR(c, result, current);
    if (!result && http >= 300 && http < 400 && redirected[0]) {
      char host[128];
      free(r.body.p);
      if (strncmp(redirected, "http://", 7) && strncmp(redirected, "https://", 8)) return NULL;
      if (!dtsRangeOrigin(redirected, host, sizeof host)) return NULL;
      if (strcmp(host, origin)) public_only = 1;
      /* HTTPS -> HTTP: followed (debrid CDNs answer on plain HTTP: Real-Debrid
       * via Debridio, where the TV's own player plays), but NO caller header
       * goes to the downgraded hop or anything after it: not credentials, not
       * even Referer/User-Agent/Origin. Only the URL travels. */
      if (!strncmp(current, "https://", 8) && !strncmp(redirected, "http://", 7)) {
        static int logged;
        downgraded = public_only = 1;
        if (!logged) {
          logged = 1;
          printf("[rede] range: HTTPS redirect to HTTP followed without request headers\n");
          fflush(stdout);
        }
      }
      snprintf(current, sizeof current, "%s", redirected);
      continue;
    }
    if (!result && http == 206 && r.valid && !r.overflow &&
        r.start == start && r.end <= end && r.body.n &&
        (uint64_t)(r.end - r.start + 1) == r.body.n) {
      if (size) *size = (long)r.body.n;
      if (total) *total = r.total;
      if (final && hop > 0) snprintf(final, 8192, "%s", current);
      if (cross) *cross = downgraded ? 2 : public_only;
      return baldeFinal(&r.body);
    }
    /* Numeric only: identify failed interval, response validation and discarded
     * partial bytes without exposing URL, request headers or response payload. */
    if(!cancelled || !__atomic_load_n(cancelled,__ATOMIC_RELAXED)) {
      printf("[range-http] start=%lld end=%lld curl=%d http=%ld got=%llu "
             "valid=%d overflow=%d responseStart=%lld responseEnd=%lld total=%lld\n",
             (long long)start,(long long)end,result,http,(unsigned long long)r.body.n,
             r.valid,r.overflow,(long long)r.start,(long long)r.end,(long long)r.total);
      fflush(stdout);
    }
    free(r.body.p);
    return NULL;
  }
  return NULL;
}
char *rede_baixar_trecho64_final(const char *url,const char *headers,
                              int64_t start,int64_t end,long *size,
                              int64_t *total,int *status,
                              volatile int *cancelled,char *final,int *cross) {
  return rede_baixar_trecho64_vigiado(url,headers,start,end,size,total,status,cancelled,
                                    final,cross,NULL,0,NULL);
}
char *rede_baixar_trecho64_cab(const char *url, const char *headers,
                              int64_t start, int64_t end, long *size,
                              int64_t *total, int *status,
                              volatile int *cancelled) {
  return rede_baixar_trecho64_final(url, headers, start, end, size, total, status, cancelled, NULL, NULL);
}

/* ONE LONG READ, LIKE THE TV'S OWN PLAYER (Samsung DTS/TrueHD converter).
 *
 * The ranged reader above asks 4 MiB at a time from up to 4 lanes. A 4K remux
 * at 60-67 Mbit/s is then ~2 requests a second on 4 connections, and TorBox's
 * CDN throttled it after about a minute and refused every connection after
 * (S95C, 13/10/2026), while the TV's player streaming the same file over one
 * connection never dropped. This asks "bytes=start-" once and hands the body
 * to `sink` as it arrives. The sink may block (backpressure: the converter is
 * paced by the TV); time spent inside it does not count as a stall. */
typedef struct {
  DtsRange r;
  int (*sink)(void *, const char *, size_t);
  void *opaque;
  int stopped, accepted;
  int64_t got;
  uint64_t lastByteMs;
  long stallMs;
} DtsFluxo;
static uint64_t fluxoAgoraMs(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return (uint64_t)t.tv_sec * 1000u + (uint64_t)t.tv_nsec / 1000000u;
}
static size_t dtsFluxoBody(void *data, size_t size, size_t count, void *user) {
  DtsFluxo *f = user;
  size_t n;
  if (size && count > SIZE_MAX / size) return 0;
  n = size * count;
  if (f->r.cancel && __atomic_load_n(f->r.cancel, __ATOMIC_RELAXED)) return 0;
  if (f->r.status >= 300 && f->r.status < 400) return n;
  if (!f->accepted) {
    /* 206 starting exactly where asked; a 200 is the whole file, usable only
     * when the request was for byte 0 (some origins ignore Range). */
    if (f->r.status == 206 && f->r.valid && f->r.start == f->r.requested) f->accepted = 1;
    else if (f->r.status == 200 && f->r.requested == 0) f->accepted = 1;
    else { f->r.overflow = 1; return 0; }
  }
  if (!f->sink(f->opaque, data, n)) { f->stopped = 1; return 0; }
  f->got += (int64_t)n;
  f->lastByteMs = fluxoAgoraMs();
  return n;
}
static int dtsFluxoProgress(void *user, long long dt, long long dn, long long ut, long long un) {
  DtsFluxo *f = user;
  (void)dt; (void)dn; (void)ut; (void)un;
  if (f->r.cancel && __atomic_load_n(f->r.cancel, __ATOMIC_RELAXED)) return 1;
  return f->stallMs > 0 && fluxoAgoraMs() - f->lastByteMs > (uint64_t)f->stallMs;
}
int rede_fluxo64(const char *url, const char *headers, int64_t start,
                 int (*sink)(void *opaque, const char *data, size_t n), void *opaque,
                 int64_t *total, int *status, volatile int *cancelled,
                 char *final, int *cross, long stall_ms, int64_t *bytes) {
  char current[8192], range[48], origin[128];
  int hop, public_only = 0, downgraded = 0;
  if (total) *total = -1;
  if (status) *status = 0;
  if (final) final[0] = 0;
  if (cross) *cross = 0;
  if (bytes) *bytes = 0;
  if (!url || !sink || strlen(url) >= sizeof current || start < 0 || !abrir()) return -1;
  if (strncmp(url, "http://", 7) && strncmp(url, "https://", 8)) return -1;
  snprintf(current, sizeof current, "%s", url);
  if (!dtsRangeOrigin(url, origin, sizeof origin)) return -1;
  snprintf(range, sizeof range, "%lld-", (long long)start);
  for (hop = 0; hop < 6; hop++) {
    DtsFluxo f;
    void *c, *list;
    int result;
    long http = 0;
    char redirected[8192] = "", *next = NULL;
    if (cancelled && __atomic_load_n(cancelled, __ATOMIC_RELAXED)) return -1;
    memset(&f, 0, sizeof f);
    f.r.requested = start; f.r.total = -1; f.r.cancel = cancelled;
    f.sink = sink; f.opaque = opaque; f.stallMs = stall_ms; f.lastByteMs = fluxoAgoraMs();
    c = pegarHandle(current);
    if (!c) return -1;
    opcoesComuns(c, 15000);                 /* connect deadline from here...      */
    curl_setopt(c, OPT_TIMEOUT_MS, (long)0); /* ...but no limit on the whole body */
    curl_setopt(c, OPT_SSL_VERIFYPEER, (long)1);
    curl_setopt(c, OPT_SSL_VERIFYHOST, (long)2);
    if (discordCa[0]) curl_setopt(c, OPT_CAINFO, discordCa);
    curl_setopt(c, OPT_URL, current);
    curl_setopt(c, OPT_RANGE, range);
    curl_setopt(c, OPT_FOLLOWLOCATION, (long)0);
    curl_setopt(c, OPT_WRITEFUNCTION, dtsFluxoBody);
    curl_setopt(c, OPT_WRITEDATA, &f);
    curl_setopt(c, OPT_HEADERFUNCTION, dtsRangeHeader);
    curl_setopt(c, OPT_HEADERDATA, &f.r);
    curl_setopt(c, OPT_XFERINFOFUNCTION, dtsFluxoProgress);
    curl_setopt(c, OPT_XFERINFODATA, &f);
    curl_setopt(c, OPT_NOPROGRESS, (long)0);
    list = downgraded ? NULL : dtsRangeHeaders(headers, public_only);
    if (list) curl_setopt(c, OPT_HTTPHEADER, list);
    result = performTmdb(c, url);
    if (curl_getinfo) {
      curl_getinfo(c, INFO_RESPONSE_CODE, &http);
      curl_getinfo(c, 1048607, &next);
      if (next && strlen(next) < sizeof redirected)
        snprintf(redirected, sizeof redirected, "%s", next);
    }
    if (status) *status = (int)http;
    if (list && slist_free) slist_free(list);
    soltarHandleR(c, result, current);
    if (bytes) *bytes = f.got;
    if (f.r.total >= 0 && total) *total = f.r.total;
    if (!result && http >= 300 && http < 400 && redirected[0]) {
      char host[128];
      if (strncmp(redirected, "http://", 7) && strncmp(redirected, "https://", 8)) return -1;
      if (!dtsRangeOrigin(redirected, host, sizeof host)) return -1;
      if (strcmp(host, origin)) public_only = 1;
      if (!strncmp(current, "https://", 8) && !strncmp(redirected, "http://", 7)) downgraded = public_only = 1;
      snprintf(current, sizeof current, "%s", redirected);
      continue;
    }
    if (f.accepted) {
      if (final && hop > 0) snprintf(final, 8192, "%s", current);
      if (cross) *cross = downgraded ? 2 : public_only;
    }
    if (f.stopped) return 1;                 /* the sink asked to stop */
    if (!result && f.accepted) return 0;     /* body ended (EOF or a capped range) */
    return -1;                               /* error: status/curl, bytes so far in *bytes */
  }
  return -1;
}

#endif  /* __EMSCRIPTEN__ */

// #382: the TV's resolver fails for minutes after boot ("Resolving timed out"). A transport failure (status 0) retries with increasing wait; an HTTP response, or an
// attempt that spent the whole deadline, ends it.
#ifndef REDE_POST_ESPERA_MS
#define REDE_POST_ESPERA_MS 1000
#endif
char *rede_postar_repetindo(const char *url, int segundos, const char *const *cab,
                            const char *corpo, int *status, int tentativas) {
  char *r = NULL;
  int k;
  for (k = 0; k < tentativas || k == 0; k++) {
    unsigned long t0 = redeAgoraMs();
    r = rede_postar_st(url, segundos, cab, corpo, status);
    if (r || !status || *status != 0 || k + 1 >= tentativas) break;
    if (redeAgoraMs() - t0 >= (unsigned long)segundos * 1000UL * 3 / 4) break;
    { struct timespec d;
      unsigned long ms = (unsigned long)REDE_POST_ESPERA_MS << k;
      d.tv_sec = (time_t)(ms / 1000); d.tv_nsec = (long)(ms % 1000) * 1000000L;
      nanosleep(&d, NULL); }
  }
  return r;
}

#ifdef __EMSCRIPTEN__
int rede_fluxo64(const char *u, const char *h, int64_t s, int (*sk)(void *, const char *, size_t), void *o,
                 int64_t *t, int *st, volatile int *c, char *f, int *x, long ms, int64_t *b) {
  (void)u; (void)h; (void)s; (void)sk; (void)o; (void)c; (void)ms;
  if (t) *t = -1;
  if (st) *st = 0;
  if (f) f[0] = 0;
  if (x) *x = 0;
  if (b) *b = 0;
  return -1;
}
char *rede_baixar_trecho64_vigiado(const char *u,const char *h,int64_t s,int64_t e,
 long *n,int64_t *t,int *st,volatile int *c,char *f,int *x,volatile int *urgent,unsigned idle,int *stalled) {
 (void)urgent;(void)idle;if(stalled)*stalled=0;
 return rede_baixar_trecho64_final(u,h,s,e,n,t,st,c,f,x);
}
char *rede_baixar_trecho64_cab(const char *u, const char *h, int64_t s, int64_t e, long *n, int64_t *t, int *st, volatile int *c) {
  (void)u; (void)h; (void)s; (void)e; (void)c;
  if (n) *n = 0;
  if (t) *t = -1;
  if (st) *st = 0;
  return NULL;
}
char *rede_baixar_trecho64_final(const char *u, const char *h, int64_t s, int64_t e, long *n, int64_t *t, int *st,
                                 volatile int *c, char *f, int *x) {
  if (f) f[0] = 0;
  if (x) *x = 0;
  return rede_baixar_trecho64_cab(u, h, s, e, n, t, st, c);
}
#endif

static unsigned long redeAgoraMs(void) {
  struct timespec ts;
  if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) return 0;
  return (unsigned long)ts.tv_sec * 1000UL + (unsigned long)ts.tv_nsec / 1000000UL;
}

// ------------------------------------------------------------ RANGE IN PIECES
//
// #92, 1.4.6 (Real-Debrid via Torrentio, LG): the CDN answers 206 to mkvass's 256 KB Range and closes the connection after 77465 bytes, EVERY time (curl 18,
// ~200 ms). The module threw the body away and asked for the SAME Range again, forever, and the subtitle never came. It is not known whether the cut is a
// ceiling per request or the CDN dropping an extra connection on the same link (mkvass opened three extras with the video playing); both sides are handled:
//   - what came STAYS, and the loop asks only for the rest, from byte ini+received;
//   - the host gets a request CEILING (what came, rounded down to 16 KB, at least REDE_CORTE_MIN), remembered for the whole session: the following requests
//     already go out in pieces that fit, without a cut and with the connection reused;
//   - rede_corte_host tells mkvass, which goes down to ONE extra connection.
#define REDE_CORTE_MIN    (32L * 1024)
#define REDE_CORTE_HOSTS  8
// CUTS on one piece before giving up. It counts only the piece the server closed in the middle, not what already came out of the ceiling size on purpose: an
// attachment of subtitle sources of 5.6 MB (#92, fansub from the report of 25/09) is 176 pieces of 32 KB, and the old limit of 32 PIECES made the piece fail
// every time, with no cut at all.
#define REDE_PEDACOS_MAX  32

// REST REFUSED (#92, v1.4.7, webOS 25 + Real-Debrid): after a cut, the request for the rest comes back with ZERO bytes in ~140 ms, every time, and the 2 s and 5 s
// retries only repeat the refusal. Whoever calls reads this right after rede_baixar_trecho_st, ON THE SAME THREAD, to back off for real.
#if !defined(NV_TPK40) && !defined(NV_UM_FIO) // otherwise stored in RedeFio
static _Thread_local int redeRestoRecusado;
#endif
int rede_resto_recusado(void) { return redeRestoRecusado; }

typedef struct { char h[96]; long teto; } CorteHost;
static CorteHost corteHost[REDE_CORTE_HOSTS];
static int corteProx;
static pthread_mutex_t corteTrava = PTHREAD_MUTEX_INITIALIZER;

// "https://a.b:443" de "https://a.b:443/x?y": o esquema e a porta contam.
static void corteHostDe(const char *u, char *h, size_t n) {
  const char *p = u ? strstr(u, "://") : NULL;
  size_t k;
  h[0] = 0;
  if (!p || n == 0) return;
  k = (size_t)(p + 3 - u) + strcspn(p + 3, "/?#");
  if (k >= n) k = n - 1;
  memcpy(h, u, k);
  h[k] = 0;
}

// PAUSE OF THE HOST THAT REFUSED THE CONNECTION (#385), only for the LATERAL read to the video (rede_lateral). In the .tpk log, the TorBox CDN node refused 11 of our
// connections within 13-15 s right after the video opened: the subtitle prefetch (5 Ranges, each in two connections) and the MKV probe over the network, at the same
// time, and the player dropped with ConnectionFailed. A CONNECTION refusal is the CDN asking for calm, just like curl 28 / 429 / 5xx in #308, so the same pace:
// 10 s, doubling up to 60 s, released on the first lateral Range that succeeds. Per host (scheme, host and port) of the requested address AND of the address where the
// connection failed (the addon's redirector and the CDN node): the next lateral Range does not pay even the 302. The player, the player's proxy, the source check and
// the rest of the app do not go through here.
#ifndef REDE_CALMA_INI_MS
#define REDE_CALMA_INI_MS 10000UL
#endif
#ifndef REDE_CALMA_MAX_MS
#define REDE_CALMA_MAX_MS 60000UL
#endif
#define REDE_CALMA_HOSTS 8
typedef struct { char h[96]; unsigned long ate, pausa; int erro, avisou; } CalmaHost;
static CalmaHost calmaHost[REDE_CALMA_HOSTS];
static int calmaProx;
static pthread_mutex_t calmaTrava = PTHREAD_MUTEX_INITIALIZER;

void rede_lateral(int sim) { redeLateral = sim ? 1 : 0; }

// curl 6 (the node name does not resolve), 7 (connection refused / no route) and 35 (the TLS handshake dropped): the connection did not even open. Deadline (28)
// and HTTP stay with whoever already handled them (rede.c retries, mkvass pauses per #308).
static int conexaoRecusada(int e) { return e == 6 || e == 7 || e == 35; }

// Is the host of `url` paused? Returns the ms left (0 = free) and the code that opened it. `*avisar` = 1 only on the first query of this pause.
static unsigned long calmaFalta(const char *url, int *erro, int *avisar) {
  char h[96];
  unsigned long agora = redeAgoraMs(), falta = 0;
  int i;
  *avisar = 0;
  corteHostDe(url, h, sizeof h);
  if (!h[0]) return 0;
  pthread_mutex_lock(&calmaTrava);
  for (i = 0; i < REDE_CALMA_HOSTS; i++)
    if (calmaHost[i].h[0] && !strcmp(calmaHost[i].h, h) && calmaHost[i].ate > agora) {
      falta = calmaHost[i].ate - agora;
      *erro = calmaHost[i].erro;
      if (!calmaHost[i].avisou) { calmaHost[i].avisou = 1; *avisar = 1; }
      break;
    }
  pthread_mutex_unlock(&calmaTrava);
  return falta;
}

// The connection to `url` failed with `erro`: opens (or doubles) the pause of the host. Returns the pause applied in ms (0 = no host).
static unsigned long calmaAbrir(const char *url, int erro) {
  char h[96];
  unsigned long agora = redeAgoraMs(), pausa;
  int i, achou = -1;
  corteHostDe(url, h, sizeof h);
  if (!h[0]) return 0;
  pthread_mutex_lock(&calmaTrava);
  for (i = 0; i < REDE_CALMA_HOSTS; i++)
    if (calmaHost[i].h[0] && !strcmp(calmaHost[i].h, h)) { achou = i; break; }
  if (achou < 0) {
    achou = calmaProx; calmaProx = (calmaProx + 1) % REDE_CALMA_HOSTS;
    snprintf(calmaHost[achou].h, sizeof calmaHost[achou].h, "%s", h);
    calmaHost[achou].pausa = 0;
  }
  // Still within the pause (another lateral thread already opened it): does not double again.
  if (calmaHost[achou].pausa && calmaHost[achou].ate > agora) pausa = calmaHost[achou].pausa;
  else {
    pausa = calmaHost[achou].pausa ? calmaHost[achou].pausa * 2 : REDE_CALMA_INI_MS;
    if (pausa > REDE_CALMA_MAX_MS) pausa = REDE_CALMA_MAX_MS;
    calmaHost[achou].pausa = pausa;
    calmaHost[achou].ate = agora + pausa;
    calmaHost[achou].avisou = 0;
  }
  calmaHost[achou].erro = erro;
  pthread_mutex_unlock(&calmaTrava);
  return pausa;
}

// Range lateral que deu certo: o host atendeu, a pausa (e o dobro) acabam.
static void calmaSoltar(const char *url) {
  char h[96];
  int i;
  corteHostDe(url, h, sizeof h);
  if (!h[0]) return;
  pthread_mutex_lock(&calmaTrava);
  for (i = 0; i < REDE_CALMA_HOSTS; i++)
    if (calmaHost[i].h[0] && !strcmp(calmaHost[i].h, h)) calmaHost[i].h[0] = 0;
  pthread_mutex_unlock(&calmaTrava);
}

long rede_corte_host(const char *url) {
  char h[96];
  long t = 0;
  int i;
  corteHostDe(url, h, sizeof h);
  if (!h[0]) return 0;
  pthread_mutex_lock(&corteTrava);
  for (i = 0; i < REDE_CORTE_HOSTS; i++)
    if (corteHost[i].teto && !strcmp(corteHost[i].h, h)) { t = corteHost[i].teto; break; }
  pthread_mutex_unlock(&corteTrava);
  return t;
}

// The host of `url` cut a 206 after `veio` bytes. It only LOWERS the ceiling.
static void corteAprender(const char *url, long veio) {
  char h[96], seg[120];
  long teto = (veio / (16L * 1024)) * (16L * 1024);
  int i, achou = -1, mudou = 0;
  if (teto < REDE_CORTE_MIN) teto = REDE_CORTE_MIN;
  corteHostDe(url, h, sizeof h);
  if (!h[0]) return;
  pthread_mutex_lock(&corteTrava);
  for (i = 0; i < REDE_CORTE_HOSTS; i++)
    if (corteHost[i].teto && !strcmp(corteHost[i].h, h)) { achou = i; break; }
  if (achou < 0) {
    achou = corteProx; corteProx = (corteProx + 1) % REDE_CORTE_HOSTS;
    snprintf(corteHost[achou].h, sizeof corteHost[achou].h, "%s", h);
    corteHost[achou].teto = teto; mudou = 1;
  } else if (teto < corteHost[achou].teto) { corteHost[achou].teto = teto; mudou = 1; }
  pthread_mutex_unlock(&corteTrava);
  if (mudou) {
    printf("[rede] %s corta Range em %ld bytes: pedidos de ate %ld KB neste host daqui em diante\n",
           rede_url_publica(url, seg, sizeof seg), veio, teto / 1024);
    fflush(stdout);
  }
}

char *rede_baixar_trecho_st(const char *url, int segundos, long long ini, long long fim,
                            long *tam, int *status, int *erro,
                            char *final, unsigned tamFinal) {
  unsigned long t0 = redeAgoraMs(),
                prazo = (unsigned long)(segundos > 0 ? segundos : 30) * 1000UL;
  long pedido = (long)(fim - ini + 1), veio = 0;
  char *buf = NULL;
  int st = 0, e = 0, pedacos = 0, cortes = 0;
  // `atual`: the address of the following pieces (the final one, after the first: without paying the redirect again). `fin`: the final address of each response.
  char atual[NV_MEDIA_URL_MAX], fin[NV_MEDIA_URL_MAX];
  if (tam) *tam = 0;
  if (status) *status = 0;
  if (erro) *erro = 0;
  if (final && tamFinal) final[0] = 0;
  redeRestoRecusado = 0;
  // #385: host paused for a refused connection. No connection: the same code, right away, so the caller treats it as the failure that has already happened.
  if (redeLateral && url) {
    int e0 = 0, avisar = 0;
    unsigned long falta = calmaFalta(url, &e0, &avisar);
    if (falta) {
      if (avisar) {
        char h[96];
        corteHostDe(url, h, sizeof h);
        printf("[rede] %s em pausa (recusou conexao, curl %d): Range lateral sem conexao por mais %lu ms\n",
               h, e0, falta);
        fflush(stdout);
      }
      if (erro) *erro = e0;
      return NULL;
    }
  }
  if (!url || pedido <= 0) return trechoUmaVez(url, segundos, ini, fim, tam, status, erro, final, tamFinal);
  snprintf(atual, sizeof atual, "%s", url);
  for (;;) {
    long long a = ini + veio, b = fim; long n = 0, teto = rede_corte_host(atual);
    int seg = segundos, cortado;
    char *r;
    if (teto <= 0) teto = rede_corte_host(url);
    if (teto > 0 && b - a + 1 > teto) b = a + teto - 1;
    if (pedacos > 0) {
      unsigned long gasto = redeAgoraMs() - t0;
      if (gasto + 1000UL > prazo) { e = e ? e : 28; goto falhou; }
      seg = (int)((prazo - gasto + 999UL) / 1000UL);
    }
    r = trechoUmaVez(atual, seg, a, b, &n, &st, &e, fin, sizeof fin);
    pedacos++;
    if (pedacos == 1 && final && tamFinal) snprintf(final, tamFinal, "%s", fin);
    // Next piece that failed bringing NOTHING, quickly (not the deadline): the server refused the rest. The difference from "slow network" is what decides the long
    // back-off in mkvass.
    if (!r && veio > 0 && n == 0 && e != 28) redeRestoRecusado = 1;
    if (!r && redeLateral && conexaoRecusada(e)) {
      // #385: the connection did not even open. Pause on the requested host and on the one that refused (the CDN node, when there was a redirect); one line only per pause.
      char h[96];
      unsigned long p = calmaAbrir(atual, e);
      if (strcmp(atual, url)) calmaAbrir(url, e);
      if (fin[0]) { char hf[96], ha[96];
        corteHostDe(fin, hf, sizeof hf); corteHostDe(atual, ha, sizeof ha);
        if (hf[0] && strcmp(hf, ha)) calmaAbrir(fin, e); }
      corteHostDe(atual, h, sizeof h);
      printf("[rede] %s recusou conexao (curl %d, Range lateral ao video): sem conexao nova a este host por %lu ms\n",
             h, e, p);
      fflush(stdout);
    }
    if (!r) goto falhou;
    // Without a 206 the server ignored the Range (200 with the start of the file): on the first request this is the usual contract (the caller gets what came); in the middle of
    // a piece already split, what would come is not the rest.
    if (redeLateral) calmaSoltar(atual);
    if (st != 206) {
      if (pedacos == 1) { if (tam) *tam = n; if (status) *status = st; return r; }
      free(r); goto falhou;
    }
    cortado = e != 0;
    { char *nv = realloc(buf, (size_t)(veio + n + 1));
      if (!nv) { free(r); goto falhou; }
      buf = nv; memcpy(buf + veio, r, (size_t)n); veio += n; buf[veio] = 0; free(r); }
    if (cortado) {
      cortes++;
      corteAprender(atual, n);
      if (strcmp(atual, url)) corteAprender(url, n);
      printf("[rede] Range %lld+%ld: %ld de %ld bytes ate aqui, pedindo o resto (pedaco %d)\n",
             ini, pedido, veio, pedido, pedacos);
      fflush(stdout);
    }
    if (fin[0]) snprintf(atual, sizeof atual, "%s", fin);
    if (veio >= pedido) break;
    // Complete response shorter than the request: the file ended.
    if (!cortado && n < b - a + 1) break;
    if (cortes >= REDE_PEDACOS_MAX) goto falhou;
  }
  if (tam) *tam = veio;
  if (status) *status = 206;
  return buf;
falhou:
  // No progress: what already came is lost (the caller asks for the piece again, and the learned ceiling makes the next request fit).
  if (veio > 0) {
    printf("[rede] Range %lld+%ld sem progresso depois de %ld bytes em %d pedaco(s) (HTTP %d, curl %d%s)\n",
           ini, pedido, veio, pedacos, st, e,
           redeRestoRecusado ? ", o servidor recusou o resto" : "");
    fflush(stdout);
  }
  free(buf);
  if (tam) *tam = 0;
  if (status) *status = st;
  if (erro) *erro = e ? e : (veio > 0 ? 18 : 0);
  return NULL;
}

char *rede_baixar_trecho(const char *url, int segundos, long ini, long fim,
                         long *tam) {
  return rede_baixar_trecho_st(url, segundos, ini, fim, tam, NULL, NULL, NULL, 0);
}

char *rede_baixar_medido(const char *url, int segundos,
                         const char *const *cabecalhos, RedeMedida *medida) {
  return rede_baixar_medido_controle(url, segundos, cabecalhos, NULL, medida);
}

char *rede_baixar_medido_controle(const char *url, int segundos,
                                  const char *const *cabecalhos,
                                  const RedeControle *controle,
                                  RedeMedida *medida) {
  int status = 0;
  unsigned long inicio = redeAgoraMs();
  char *corpo;
  long limite = controle ? controle->max_bytes : 0;
  volatile int *cancel = controle ? controle->cancelado : NULL;
  redeLimiteLocal = limite > 0 ? limite : 0;
  redeCancelLocal = cancel;
  redeLimitouLocal = 0;
  redeCancelouLocal = 0;
  redeBytesLocal = 0;
  corpo = rede_baixar_st(url, segundos, cabecalhos, &status);
  if (medida) {
    medida->status = status;
    medida->bytes = redeBytesLocal;
    medida->ms = redeAgoraMs() - inicio;
    medida->limitado = redeLimitouLocal;
    medida->cancelado = redeCancelouLocal;
  }
  redeLimiteLocal = 0;
  redeCancelLocal = NULL;
  redeLimitouLocal = 0;
  redeCancelouLocal = 0;
  redeBytesLocal = 0;
  return corpo;
}

char *rede_baixar_bin_medido_controle(const char *url, int segundos,
                                      const char *const *cabecalhos,
                                      const RedeControle *controle,
                                      long *tam, RedeMedida *medida) {
  int status = 0;
  unsigned long inicio = redeAgoraMs();
  char *corpo;
  long limite = controle ? controle->max_bytes : 0;
  volatile int *cancel = controle ? controle->cancelado : NULL;
  redeLimiteLocal = limite > 0 ? limite : 0;
  redeCancelLocal = cancel;
  redeLimitouLocal = 0;
  redeCancelouLocal = 0;
  redeBytesLocal = 0;
  corpo = rede_baixar_st(url, segundos, cabecalhos, &status);
  if (tam) *tam = redeBytesLocal;
  if (medida) {
    medida->status = status;
    medida->bytes = redeBytesLocal;
    medida->ms = redeAgoraMs() - inicio;
    medida->limitado = redeLimitouLocal;
    medida->cancelado = redeCancelouLocal;
  }
  redeLimiteLocal = 0;
  redeCancelLocal = NULL;
  redeLimitouLocal = 0;
  redeCancelouLocal = 0;
  redeBytesLocal = 0;
  return corpo;
}
