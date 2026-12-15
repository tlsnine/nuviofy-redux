#include "sessao.h"
#include "idioma.h"
#include "nuvem.h"
#include "dados.h"
#include "js.h"
#include "jsw.h"
#include "perfisessao.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <pthread.h>
#include <errno.h>

// Isolated session fixtures may omit the profile producer; complete apps
// always link it. Token boundaries invalidate ownership without UI callbacks.
#if defined(__APPLE__) && (defined(__GNUC__) || defined(__clang__))
extern void perfis_invalidar_sessao(void) __attribute__((weak_import));
#elif defined(__GNUC__) || defined(__clang__)
extern void perfis_invalidar_sessao(void) __attribute__((weak));
#else
#include "perfis.h"
#endif
static void invalidarPerfil(void) {
  if (perfis_invalidar_sessao) perfis_invalidar_sessao();
}
static void identidadePerfilTravar(void) {
  uint64_t geracao;
  do { geracao = nv_perfil_sessao_ler(); } while (!nv_perfil_sessao_travar(geracao));
}

#define ARQ_SESSAO "sessao.txt"
#define ARQ_LOCAL  "modo-local.txt"
// Local-only mode (sessao.h). Main thread only: read at sessao_iniciar, changed by the screens.
static int modoLocal;
// MEASURED: the start response itself carries `poll_interval_seconds` (3 on today's
// server). This value is only the default for when it does not come: the real
// interval comes from the server, which is the one that knows what cost it can bear.
#define POLL_MS      3000
// After this the server code expires anyway; carrying on asking only wastes the
// device's battery and shows a dead code on the screen.
#define LOGIN_LIMITE_MS 600000

// TOKEN STATE, guarded by tokTrava (#203). Renewal and RPC run on several threads at
// the same time (sync.c, contapend.c, visto.c, perfilsel.c via perfis.c, the login
// thread), and whoever builds "Bearer <token>" reads from other threads (recomenda.c,
// avisos.c). Without a lock, a reader could take the JWT half-written (a false 401,
// which means more renewals), and two threads renewed with the SAME refresh token (the
// second gets 400 and logs everyone out).
//
// LOCK RULES:
//  - tokTrava is NEVER held during the network (nuvem_post/nuvem_tabela). Whoever is
//    going to talk to the server copies the token into a local buffer and releases it.
//  - Lock order: tokTrava -> dadosTrava (gravarSessao/dados_apagar under tokTrava).
//    The identity change also takes the profile publication lock; its consumers do not
//    call sessao_* while holding it. dados.c never calls back here. Whoever holds the
//    lock of another module may call sessao_* (tokTrava is a leaf), but not the other way round.
//  - Renewal is ONE thread at a time (renovando + tokCond): see renovarToken.
static pthread_mutex_t tokTrava = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  tokCond  = PTHREAD_COND_INITIALIZER;
static int      renovando;        // a thread is in the middle of the renewal
static unsigned rodada;           // +1 a cada renovacao terminada
static int      rodadaRes;        // resultado da ultima rodada (1/0/-1)
static int      rodadaSt;         // HTTP da ultima rodada

#define TOKMAX 3000
static char acesso[TOKMAX];
static char renovar[TOKMAX];
static char sub[80];
static int  anonima;              // 1 when the token is from the anonymous session
static long expiraEm;             // `exp` do JWT, em segundos

static SesEstado estado = SES_DESLOGADO;
static char codigo[64];
static char urlLogin[400];
static char nonce[64];
static char erro[240];

static unsigned pollMs = POLL_MS;

// Login por e-mail (#216). Os dois textos vivem so ate o pedido sair.
static char emailPend[256], senhaPend[256];
static int  emailPedido;          // pedido guardado ate o fio do QR acabar
static char erroEmail[240];

static pthread_t fio;
static int fioVivo;
static int passoPronto;           // o fio terminou; a proxima etapa pode ir
static unsigned proximoPoll;
static unsigned loginComecouMs;

// ---------------------------------------------------------------- JWT

// base64url -> bytes. Only what is needed to read the JWT payload: it neither checks
// the signature nor tries to be general. An invalid JWT here becomes "no sub and no
// exp", which the callers already handle.
static int b64url(const char *s, size_t n, char *dst, size_t tam) {
  static const char *tab =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
  unsigned acc = 0;
  int bits = 0;
  size_t i, w = 0;
  for (i = 0; i < n; i++) {
    const char *p = strchr(tab, s[i]);
    if (!p) continue;
    acc = (acc << 6) | (unsigned)(p - tab);
    bits += 6;
    if (bits >= 8) {
      bits -= 8;
      if (w + 1 >= tam) return 0;
      dst[w++] = (char)((acc >> bits) & 0xFF);
    }
  }
  dst[w] = 0;
  return 1;
}

// Reads `sub` and `exp` from the payload. Without this the app does not know whose the
// session is or when it expires, and would only find out through a 401, after the
// operation had already failed once.
// Call with tokTrava held (or before another thread exists, in sessao_iniciar). `sub`
// is only rewritten when it CHANGES: sessao_usuario() returns the pointer and is read
// without a lock by ~30 callers. On a renewal for the same user the text is identical
// and must not pass through "" in the middle.
static void lerJwt(const char *token) {
  const char *p1, *p2;
  char payload[2200], s[sizeof sub];
  long exp = 0;
  s[0] = 0;
  if (token && *token && (p1 = strchr(token, '.')) && (p2 = strchr(p1 + 1, '.')) &&
      b64url(p1 + 1, (size_t)(p2 - p1 - 1), payload, sizeof payload)) {
    const char *fim = payload + strlen(payload);
    js_texto(payload, fim, "sub", s, sizeof s);
    exp = (long)js_num(payload, fim, "exp", 0);
  }
  if (strcmp(sub, s)) {
    identidadePerfilTravar();
    invalidarPerfil();
    snprintf(sub, sizeof sub, "%s", s);
    nv_perfil_sessao_destravar();
  }
  expiraEm = exp;
}

// JWT shape (three non-empty parts, no spaces): only the SHAPE, the signature belongs to
// the server. It serves to refuse garbage written by a failure in the middle of the login.
static int jwtValido(const char *t) {
  const char *p1, *p2;
  if (!t || !*t || strpbrk(t, " \t\r\n")) return 0;
  p1 = strchr(t, '.');
  if (!p1 || p1 == t) return 0;
  p2 = strchr(p1 + 1, '.');
  if (!p2 || p2 == p1 + 1 || !p2[1]) return 0;
  return 1;
}

// 30 s slack, same as the web: a token that expires during the request comes back as a
// 401 and costs the whole trip. The Worker (sessao_token_copiar) uses 60 s.
// tokTrava held.
static int vencidoEm(long folga) {
  if (!acesso[0]) return 1;
  if (!expiraEm) return 0;   // no readable exp, only the server can say
  return expiraEm <= (long)time(NULL) + folga;
}
static int vencido(void) { return vencidoEm(30); }

// SERVER FAILURE, not the person's (#215): no response, 429 or 5xx. In these cases
// nothing the TV has is invalid (the token, the refresh token, the code), and deleting
// any of them would turn a server outage of hours into an account lost on this device.
static int falhaServidor(int st) { return st == 0 || st == 429 || st >= 500; }

// The on-screen phrase for "o servidor da conta nao respondeu". i18n in the FORMAT, as
// in the rest of this file: the final phrase, with the number, would never match the key.
// #418: consume only the numeric curl prefix. Backend error text can contain
// a URL or credentials; neither it nor a server response belongs in this log.
static int loginCurl(int st) {
  int r = 0;
  const char *t = nuvem_ultimo_erro();
  if (!st && t) sscanf(t, "curl %d", &r);
  return r;
}
static const char *loginClasse(int st) {
  int r = loginCurl(st);
  if (st) return st >= 200 && st < 300 ? "response" : "HTTP";
  switch (r) {
    case 28: return "timeout";
    case 5: case 6: return "DNS";
    case 35: case 51: case 53: case 54: case 58: case 59:
    case 60: case 64: case 66: case 77: case 80: case 82:
    case 83: case 90: case 91: return "TLS";
    case 7: case 18: case 52: case 55: case 56: return "connection";
    default: return "transport";
  }
}
static void anexarTransporte(char *dst, unsigned tam, int st) {
  const char *classe = loginClasse(st), *frase = NULL;
  if (st) return;
  if (!strcmp(classe, "timeout")) frase = i18n("O servidor não respondeu dentro do prazo.");
  else if (!strcmp(classe, "TLS")) frase = i18n("A conexão segura (TLS) não fechou.");
  else if (!strcmp(classe, "DNS")) frase = i18n("O nome do servidor não foi encontrado (DNS). Costuma ser rede da casa ou servidor fora do ar.");
  if (frase) snprintf(dst, tam, "%s [%s; curl %d]", frase, classe, loginCurl(st));
  else {
    size_t n = strlen(dst);
    if (n < tam) snprintf(dst + n, tam - n, " [%s; curl %d]", classe, loginCurl(st));
  }
}

// Three attempts on the login worker, with 1s/2s backoff. No refresh-token
// retries here: rotating refresh tokens are handled separately in renovarToken.
static char *loginPost(const char *etapa, const char *path, const char *body,
                       const char *bearer, int *st) {
  int tentativa;
  for (tentativa = 1; ; tentativa++) {
    int r, transitorio, espera;
    char *resp = nuvem_post(path, body, bearer, st);
    if (resp && *st >= 200 && *st < 300) return resp;
    r = loginCurl(*st);
    transitorio = *st == 429 || *st >= 500 || (!*st &&
      (r == 0 || r == 5 || r == 6 || r == 7 || r == 18 || r == 28 ||
       r == 35 || r == 52 || r == 55 || r == 56));
    espera = transitorio && tentativa < 3 ? 1 << (tentativa - 1) : 0;
    // Manual login takes priority over further QR retries on the shared worker.
    if (emailPedido && strcmp(etapa, "email")) espera = 0;
    printf("[login] stage=%s class=%s http=%d curl=%d attempt=%d utc=%lld backoff_ms=%d\n",
           etapa, loginClasse(*st), *st, r, tentativa, (long long)time(NULL), espera * 1000);
    fflush(stdout);
    if (!espera) return resp;
    free(resp);
    { struct timespec restante = { espera, 0 };
      while (nanosleep(&restante, &restante) < 0 && errno == EINTR) {} }
  }
}
static char *loginRpc(const char *funcao, const char *body, const char *bearer, int *st) {
  char path[300];
  snprintf(path, sizeof path, "/rest/v1/rpc/%s", funcao);
  return loginPost(funcao, path, body, bearer, st);
}

static void erroServidor(int st) {
  if (st) snprintf(erro, sizeof erro,
                   i18n("O servidor da conta Nuvio não respondeu (HTTP %d). Tente de novo em alguns minutos."), st);
  else    snprintf(erro, sizeof erro, "%s",
                   i18n("O servidor da conta Nuvio não respondeu. Tente de novo em alguns minutos."));
  anexarTransporte(erro, sizeof erro, st);
}

// ---------------------------------------------------------------- disco

// tokTrava presa (ordem tokTrava -> dadosTrava).
static void gravarSessao(void) {
  char buf[6400];
  snprintf(buf, sizeof buf, "%s\n%s\n%d\n", acesso, renovar, anonima ? 1 : 0);
  dados_gravar(ARQ_SESSAO, buf);
  // New login or renewed token: without this in IndexedDB, the next opening does not find
  // the session (or finds the previous one). It does not wait for its turn in the
  // download: see dados_sincronizar_logo.
  dados_sincronizar_logo();
}

// tokTrava presa.
static void limpar(void) {
  int mudou = acesso[0] || renovar[0] || sub[0];
  if (mudou) { identidadePerfilTravar(); invalidarPerfil(); }
  acesso[0] = renovar[0] = sub[0] = 0;
  anonima = 0;
  expiraEm = 0;
  if (mudou) nv_perfil_sessao_destravar();
}

// ---------------------------------------------------------------- respostas

// Stores the tokens of an authentication response. Serves the three formats that
// appear: /auth/v1/signup, /auth/v1/token and the exchange function. All of them carry
// access_token/refresh_token, some at the root and others inside "session".
// Extracts without a lock; whoever writes is gravarTokensL (lock held).
static int extrairTokens(const char *corpo, char *a, char *r /* TOKMAX cada */) {
  const char *fim, *ses;
  if (!corpo) return 0;
  fim = corpo + strlen(corpo);
  a[0] = r[0] = 0;
  js_texto(corpo, fim, "access_token", a, TOKMAX);
  js_texto(corpo, fim, "refresh_token", r, TOKMAX);
  if (!a[0]) {
    ses = strstr(corpo, "\"session\"");
    if (ses) {
      js_texto(ses, fim, "access_token", a, TOKMAX);
      js_texto(ses, fim, "refresh_token", r, TOKMAX);
    }
  }
  return a[0] && jwtValido(a);
}

// tokTrava presa.
static void gravarTokensL(const char *a, const char *r, int ehAnonima) {
  // ATOMIC (#223): what was already there (previous session, anonymous) is only replaced
  // when the new response is complete; a broken response does not leave half a session.
  // And under tokTrava (#203): no reader sees half of the JWT.
  snprintf(acesso, sizeof acesso, "%s", a);
  snprintf(renovar, sizeof renovar, "%s", r);
  anonima = ehAnonima ? 1 : 0;
  lerJwt(acesso);
  gravarSessao();
}

static int guardarTokens(const char *corpo, int ehAnonima) {
  char a[TOKMAX], r[TOKMAX];
  a[0] = r[0] = 0;
  if (!extrairTokens(corpo, a, r)) return 0;
  pthread_mutex_lock(&tokTrava);
  gravarTokensL(a, r, ehAnonima);
  pthread_mutex_unlock(&tokTrava);
  return 1;
}

// Copy of the current token into a caller's buffer (to go to the network without the lock).
static void copiarAcesso(char *dst, size_t n) {
  pthread_mutex_lock(&tokTrava);
  snprintf(dst, n, "%s", acesso);
  pthread_mutex_unlock(&tokTrava);
}

// ---------------------------------------------------------------- anonima

static int sessaoAnonima(void) {
  char *resp;
  int st = 0;
  // Same body as the web: the `data` marks where the session came from, and the server
  // uses that in its reports.
  resp = loginPost("anonymous-signup", "/auth/v1/signup",
                    "{\"data\":{\"tv_client\":\"webos\"}}", NULL, &st);
  if (resp && st >= 200 && st < 300 && guardarTokens(resp, 1)) { free(resp); return 1; }
  free(resp);
  // A transport/server failure cannot be fixed by changing the grant. Only
  // an HTTP rejection of signup justifies the legacy anonymous-grant fallback.
  if (falhaServidor(st) || (st >= 200 && st < 300)) {
    erroServidor(st);
    if (st >= 200 && st < 300) {
      snprintf(erro, sizeof erro, "HTTP %d [response]", st);
      printf("[login] stage=anonymous-response class=response http=%d curl=0 utc=%lld\n",
             st, (long long)time(NULL));
    }
    return 0;
  }
  resp = loginPost("anonymous-grant", "/auth/v1/token?grant_type=anonymous", "{}", NULL, &st);
  if (resp && st >= 200 && st < 300 && guardarTokens(resp, 1)) { free(resp); return 1; }
  printf("[sessao] sessao anonima: HTTP %d class=%s\n", st, loginClasse(st));
  if (falhaServidor(st)) erroServidor(st);
  else snprintf(erro, sizeof erro, "sessao anonima recusada (HTTP %d)", st);
  free(resp);
  return 0;
}

// ---------------------------------------------------------------- renovacao

static void apagar(volatile char *p, size_t n) { while (n--) *p++ = 0; }

// ONE RENEWAL AT A TIME (#203). `visto` is the token with which the caller took the 401;
// NULL when the renewal is because of expiry (token expired before the RPC).
//   - If another thread has already swapped the token (acesso != visto, or it is no
//     longer expired), it does not renew: it returns 1 and the caller repeats with the
//     new token.
//   - If another thread is renewing right now, it waits for that one to finish (tokCond)
//     and uses THEIR result: ten threads with a 401 in the same second make ONE renewal,
//     and with the server on 504 they make ONE request, not ten.
//   - Only the renewing thread goes to the network, and without tokTrava held.
// Without `visto`, it renews only if the token expires within `folga` seconds or less.
// 1 = renewed (by this thread or another); 0 = refused for real (session ended);
// -1 = the server did not respond: the session STAYS, and the next call tries again.
// *stOut receives the HTTP status of the renewal that decided.
static int renovarToken(const char *visto, long folga, int *stOut) {
  Jsw w;
  char *resp;
  char r[TOKMAX], a2[TOKMAX], r2[TOKMAX];
  int st = 0, ok, ehAnon;
  *stOut = 0;
  pthread_mutex_lock(&tokTrava);
  for (;;) {
    if (visto ? (acesso[0] && strcmp(acesso, visto)) : (acesso[0] && !vencidoEm(folga))) {
      pthread_mutex_unlock(&tokTrava);
      return 1;
    }
    if (!renovar[0]) { pthread_mutex_unlock(&tokTrava); return 0; }
    if (!renovando) break;
    { unsigned minha = rodada;
      while (renovando && rodada == minha) pthread_cond_wait(&tokCond, &tokTrava);
      if (rodada != minha && rodadaRes <= 0) {
        // The round I was waiting for failed: I inherit its result instead of hitting the server
        // again with the same refresh token.
        int res = rodadaRes;
        *stOut = rodadaSt;
        pthread_mutex_unlock(&tokTrava);
        return res;
      }
    }
    // The round finished well (or was from another session): re-evaluates from the top.
  }
  renovando = 1;
  snprintf(r, sizeof r, "%s", renovar);
  ehAnon = anonima;
  pthread_mutex_unlock(&tokTrava);

  jsw_iniciar(&w);
  jsw_obj_ini(&w);
  jsw_cs(&w, "refresh_token", r);
  jsw_obj_fim(&w);
  resp = nuvem_post("/auth/v1/token?grant_type=refresh_token",
                    jsw_texto_final(&w), NULL, &st);
  jsw_livre(&w);
  ok = (resp && st >= 200 && st < 300 && extrairTokens(resp, a2, r2));
  free(resp);

  pthread_mutex_lock(&tokTrava);
  // THE SESSION MAY HAVE CHANGED during the network: sessao_sair, or a new login. A
  // response to a refresh token that is no longer the session's writes nothing and, if it
  // is a refusal, does not delete anyone's new session.
  if (strcmp(renovar, r)) {
    rodadaRes = 1;   // quem esperava reavalia contra a sessao nova
  } else if (ok) {
    gravarTokensL(a2, r2, ehAnon);
    rodadaRes = 1;
  } else if (falhaServidor(st)) {
    rodadaRes = -1;
  } else {
    // A refused renewal is the end of the session, not a transient error: insisting with an
    // invalid refresh token returns 400 forever. DECISION (#203): it keeps logging out from
    // here, from a work thread. That is what the app already did, and it is right ONLY
    // because now (a) it is a 4xx refusal from the server, never a transport failure
    // (#215), and (b) the renewal is unique: the 400 of "refresh token ja usado" (already
    // used) that the race produced between two threads of this app no longer happens. A 4xx
    // here really is the server saying the session is over.
    printf("[sessao] renovacao recusada (HTTP %d): saindo\n", st);
    limpar();
    dados_apagar(ARQ_SESSAO);
    estado = SES_DESLOGADO;
    rodadaRes = 0;
  }
  rodadaSt = st;
  rodada++;
  renovando = 0;
  ok = rodadaRes;
  pthread_cond_broadcast(&tokCond);
  pthread_mutex_unlock(&tokTrava);
  apagar(r, sizeof r);
  *stOut = st;
  if (ok < 0) {
    // THE SERVER WENT DOWN, NOT THE TOKEN (#215). Until now any renewal failure deleted the
    // session from disk: with the account server at 504 for hours, every TV whose token
    // expired in that interval left the account on its own, and could not get back in,
    // because the login talks to the same server. Only a REFUSAL (4xx) ends the session.
    printf("[sessao] renovacao sem resposta do servidor (HTTP %d): sessao mantida\n", st);
    nuvem_falhou();
  }
  return ok;
}

// ---------------------------------------------------------------- RPC

// Same logic for RPC/function (POST) and table (GET). The token goes to the network as a
// LOCAL COPY, never the `acesso` buffer (which another thread may rewrite).
static char *pedir(int tabela, const char *a1, const char *a2, int *status) {
  char tok[TOKMAX];
  char *resp;
  int st = 0, precisa, temR;
  if (!nuvem_pronta()) { if (status) *status = 0; return NULL; }
  // Expired token and the server not answering the renewal: does not even try the RPC (it
  // would return 401 and ask for another renewal). The status is the renewal's, so the
  // caller knows the failure is the server's and uses the copy (sync.c).
  pthread_mutex_lock(&tokTrava);
  precisa = vencido() && renovar[0];
  pthread_mutex_unlock(&tokTrava);
  if (precisa) {
    int stR;
    if (renovarToken(NULL, 30, &stR) < 0) { if (status) *status = stR; return NULL; }
  }
  copiarAcesso(tok, sizeof tok);
  resp = tabela ? nuvem_tabela(a1, a2, tok, &st) : nuvem_post(a1, a2, tok, &st);
  pthread_mutex_lock(&tokTrava);
  temR = renovar[0] != 0;
  pthread_mutex_unlock(&tokTrava);
  if (st == 401 && temR) {
    int rr, stR;
    free(resp);
    rr = renovarToken(tok, 30, &stR);
    if (rr <= 0) { if (status) *status = rr < 0 ? stR : 401; return NULL; }
    copiarAcesso(tok, sizeof tok);
    resp = tabela ? nuvem_tabela(a1, a2, tok, &st) : nuvem_post(a1, a2, tok, &st);
  }
  apagar(tok, sizeof tok);
  if (status) *status = st;
  // 429 also brakes: it is the server asking for fewer requests, and the sync cycle would
  // send ten more straight after.
  if (!resp || st == 0 || st == 429 || st >= 500) nuvem_falhou();
  else nuvem_ok();
  return resp;
}

static char *chamar(const char *caminho, const char *corpo, int *status) {
  return pedir(0, caminho, corpo, status);
}

char *sessao_rpc(const char *funcao, const char *corpoJson, int *status) {
  char caminho[300];
  if (!funcao || !*funcao) return NULL;
  snprintf(caminho, sizeof caminho, "/rest/v1/rpc/%s", funcao);
  return chamar(caminho, corpoJson, status);
}

char *sessao_tabela(const char *tabela, const char *consulta, int *status) {
  return pedir(1, tabela, consulta, status);
}

char *sessao_funcao(const char *nome, const char *corpoJson, int *status) {
  char caminho[300];
  if (!nome || !*nome) return NULL;
  snprintf(caminho, sizeof caminho, "/functions/v1/%s", nome);
  return chamar(caminho, corpoJson, status);
}

// ---------------------------------------------------------------- login

// Steps 1+2, in the thread: anonymous session and code request.
static void *fioPedir(void *u) {
  Jsw w;
  char *resp;
  char tok[TOKMAX];
  int st = 0, precisaAnon;
  (void)u;
#ifdef NV_TPK40
  nv_tpk40_etapa("note sign-in-thread started");   // rastro do Tizen 4/5 (#180)
#endif
  erro[0] = 0;
  codigo[0] = 0;
  urlLogin[0] = 0;

  pthread_mutex_lock(&tokTrava);
  precisaAnon = !acesso[0] || (anonima && vencido());
  pthread_mutex_unlock(&tokTrava);
  if (precisaAnon) {
    if (!sessaoAnonima()) {
      if (!emailPedido && estado != SES_EMAIL) estado = SES_ERRO;
      passoPronto = 1;
      return NULL;
    }
  }
  copiarAcesso(tok, sizeof tok);

  // MEASURED against the server: an empty `p_redirect_base_url` returns 400 with "Invalid
  // TV login redirect base URL". There is no login without this configuration, and trying
  // anyway would only produce an error the person cannot resolve.
  if (!nuvem_base_login()[0]) {
    snprintf(erro, sizeof erro, "pacote sem endereco de login configurado");
    estado = SES_ERRO;
    passoPronto = 1;
    return NULL;
  }

  // MEASURED: the nonce MUST be a UUID. With an own identifier, even a unique one, the
  // server returns 400 "Invalid device nonce".
  dados_uuid(nonce, sizeof nonce);

  jsw_iniciar(&w);
  jsw_obj_ini(&w);
  jsw_cs(&w, "p_device_nonce", nonce);
  jsw_cs(&w, "p_redirect_base_url", nuvem_base_login());
  jsw_cs(&w, "p_device_name", "LG webOS (Nuvio nativo)");
  jsw_obj_fim(&w);
  resp = loginRpc("start_tv_login_session", jsw_texto_final(&w), tok, &st);

  // An old server refuses p_device_name; the web repeats without it. Without this second
  // attempt the login simply does not exist in those projects.
  if (resp && nuvem_erro_ausente(resp)) {
    free(resp);
    jsw_livre(&w);
    jsw_iniciar(&w);
    jsw_obj_ini(&w);
    jsw_cs(&w, "p_device_nonce", nonce);
    jsw_cs(&w, "p_redirect_base_url", nuvem_base_login());
    jsw_obj_fim(&w);
    resp = loginRpc("start_tv_login_session", jsw_texto_final(&w), tok, &st);
  }
  jsw_livre(&w);

  if (resp && st >= 200 && st < 300) {
    const char *fim = resp + strlen(resp);
    double intervalo;
    js_texto(resp, fim, "code", codigo, sizeof codigo);
    // MEASURED: the response already carries the COMPLETE URL, with the code in the query.
    // Assembling "base + ?code=" by hand would give the same result today and would break
    // on the day the server changes the format. Using what it sends costs nothing.
    js_texto(resp, fim, "web_url", urlLogin, sizeof urlLogin);
    intervalo = js_num(resp, fim, "poll_interval_seconds", 0);
    if (intervalo >= 1.0 && intervalo <= 60.0) pollMs = (unsigned)(intervalo * 1000.0);
  }
  if (!codigo[0]) {
    // Status/class only: a server may echo request data in its error body.
    printf("[login] stage=code-response class=%s http=%d curl=%d utc=%lld\n",
           loginClasse(st), st, loginCurl(st), (long long)time(NULL));
    if (falhaServidor(st)) erroServidor(st);
    else if (st >= 200 && st < 300) snprintf(erro, sizeof erro, "HTTP %d [response]", st);
    else snprintf(erro, sizeof erro,
                  i18n("O servidor da conta Nuvio recusou o pedido do código (HTTP %d). Tente de novo em alguns minutos."), st);
    if (!emailPedido && estado != SES_EMAIL) estado = SES_ERRO;
  } else {
    if (!urlLogin[0])
      snprintf(urlLogin, sizeof urlLogin, "%s?code=%s", nuvem_base_login(), codigo);
    if (!emailPedido && estado != SES_EMAIL) estado = SES_AGUARDANDO;
  }
  free(resp);
  apagar(tok, sizeof tok);
  passoPronto = 1;
  return NULL;
}

// Step 3: asks whether they have already authorised; when so, exchanges it for the token.
static void *fioPoll(void *u) {
  Jsw w;
  char *resp;
  int st = 0;
  char status[48];
  char tok[TOKMAX];
  (void)u;
  copiarAcesso(tok, sizeof tok);

  jsw_iniciar(&w);
  jsw_obj_ini(&w);
  jsw_cs(&w, "p_code", codigo);
  jsw_cs(&w, "p_device_nonce", nonce);
  jsw_obj_fim(&w);
  resp = loginRpc("poll_tv_login_session", jsw_texto_final(&w), tok, &st);
  jsw_livre(&w);

  status[0] = 0;
  if (resp && st >= 200 && st < 300)
    js_texto(resp, resp + strlen(resp), "status", status, sizeof status);
  free(resp);

  // "approved"/"authorized"/"ready": the server does not publish the list, so anything
  // that is NOT pending/expired tries the exchange. A refused exchange costs nothing; an
  // unknown state treated as pending would leave the user stuck on a screen that could
  // already have moved on.
  if (status[0] && strcmp(status, "pending") && strcmp(status, "expired") &&
      strcmp(status, "cancelled")) {
    estado = SES_TROCANDO;
    jsw_iniciar(&w);
    jsw_obj_ini(&w);
    jsw_cs(&w, "code", codigo);
    jsw_cs(&w, "device_nonce", nonce);
    jsw_obj_fim(&w);
    resp = loginPost("exchange", "/functions/v1/tv-logins-exchange", jsw_texto_final(&w),
                      tok, &st);
    jsw_livre(&w);
    if (resp && st >= 200 && st < 300 && guardarTokens(resp, 0)) {
      estado = SES_LOGADO;
      codigo[0] = 0;
      printf("[sessao] logado como %s\n", sub[0] ? sub : "(sem sub)");
    } else if (falhaServidor(st)) {
      // AUTHORISED, but the server did not answer the exchange: the code is still valid, so
      // the TV keeps waiting, and the next poll round tries the exchange again. The person
      // does not need to scan again.
      printf("[sessao] troca do codigo sem resposta do servidor (HTTP %d): tento de novo\n", st);
      estado = SES_AGUARDANDO;
    } else {
      printf("[sessao] troca do codigo recusada (HTTP %d)\n", st);
      snprintf(erro, sizeof erro, i18n("troca de codigo recusada (HTTP %d)"), st);
      estado = SES_ERRO;
    }
    free(resp);
  } else if (!strcmp(status, "expired") || !strcmp(status, "cancelled")) {
    snprintf(erro, sizeof erro, "o código expirou");
    estado = SES_ERRO;
  }
  apagar(tok, sizeof tok);
  passoPronto = 1;
  return NULL;
}

// ---------------------------------------------------------------- e-mail


// THE PHRASE, never the raw body: the GoTrue error body carries no secret, but it comes
// in English and with an internal code. Two formats coexist: the old
// {"error":"invalid_grant","error_description":"Invalid login credentials"} and the new
// {"error_code":"invalid_credentials","msg":"..."}.
void sessao_email_erro_de(int st, const char *corpo, char *dst, unsigned tam) {
  char cod[80], desc[200];
  const char *fim;
  cod[0] = desc[0] = 0;
  if (corpo) {
    fim = corpo + strlen(corpo);
    js_texto(corpo, fim, "error_code", cod, sizeof cod);
    if (!cod[0]) js_texto(corpo, fim, "error", cod, sizeof cod);
    js_texto(corpo, fim, "error_description", desc, sizeof desc);
    if (!desc[0]) js_texto(corpo, fim, "msg", desc, sizeof desc);
    if (!desc[0]) js_texto(corpo, fim, "message", desc, sizeof desc);
  }
  if (st == 0 || st >= 500) {
    if (st) snprintf(dst, tam, i18n("O servidor da conta Nuvio não respondeu (HTTP %d). Tente de novo em alguns minutos."), st);
    else    snprintf(dst, tam, "%s", i18n("O servidor da conta Nuvio não respondeu. Tente de novo em alguns minutos."));
  } else if (st == 429 || !strcmp(cod, "over_request_rate_limit") ||
             !strcmp(cod, "over_email_send_rate_limit")) {
    snprintf(dst, tam, "%s", i18n("Muitas tentativas. Espere um minuto e tente de novo."));
  } else if (!strcmp(cod, "email_not_confirmed") || strstr(desc, "not confirmed")) {
    snprintf(dst, tam, "%s", i18n("Este e-mail ainda não foi confirmado. Abra o link que a Nuvio mandou e tente de novo."));
  } else if (!strcmp(cod, "invalid_credentials") || !strcmp(cod, "invalid_grant") ||
             strstr(desc, "Invalid login credentials") || st == 400) {
    snprintf(dst, tam, "%s", i18n("E-mail ou senha incorretos."));
  } else {
    snprintf(dst, tam, i18n("O servidor da conta Nuvio recusou o login (HTTP %d)."), st);
  }
}

static void *fioEmail(void *u) {
  Jsw w;
  char *resp;
  int st = 0;
  (void)u;
  jsw_iniciar(&w);
  jsw_obj_ini(&w);
  jsw_cs(&w, "email", emailPend);
  jsw_cs(&w, "password", senhaPend);
  jsw_obj_fim(&w);
  apagar(senhaPend, sizeof senhaPend);
  resp = loginPost("email", "/auth/v1/token?grant_type=password", jsw_texto_final(&w), NULL, &st);
  { char *t = (char *)jsw_texto_final(&w); if (t) apagar(t, strlen(t)); }
  jsw_livre(&w);
  apagar(emailPend, sizeof emailPend);
  if (resp && st >= 200 && st < 300 && guardarTokens(resp, 0)) {
    erroEmail[0] = 0;
    codigo[0] = 0;
    estado = SES_LOGADO;
    printf("[sessao] logado por e-mail como %s\n", sub[0] ? sub : "(sem sub)");
  } else {
    // Only the status goes to the log: the GoTrue error body repeats the e-mail in some
    // versions ("User with email x not found").
    printf("[login] stage=email-response class=%s http=%d curl=%d utc=%lld\n",
           loginClasse(st), st, loginCurl(st), (long long)time(NULL));
    sessao_email_erro_de(st == 200 ? 0 : st, resp, erroEmail, sizeof erroEmail);
    anexarTransporte(erroEmail, sizeof erroEmail, st);
    if (st >= 200 && st < 300)
      snprintf(erroEmail, sizeof erroEmail, "%s [response]", i18n("O servidor da conta Nuvio não respondeu. Tente de novo em alguns minutos."));
    estado = SES_DESLOGADO;
  }
  if (resp) { apagar(resp, strlen(resp)); free(resp); }
  passoPronto = 1;
  return NULL;
}

static void soltar(void *(*rotina)(void *));

void sessao_login_email(const char *email, const char *senha) {
  if (!nuvem_pronta()) {
    snprintf(erroEmail, sizeof erroEmail, "%s", i18n("Este pacote foi montado sem servidor."));
    return;
  }
  if (estado == SES_EMAIL || emailPedido) return;
  snprintf(emailPend, sizeof emailPend, "%s", email ? email : "");
  snprintf(senhaPend, sizeof senhaPend, "%s", senha ? senha : "");
  erroEmail[0] = 0;
  // The QR stops here: with the state out of AGUARDANDO (waiting), the poll is not
  // rescheduled. A code request or poll already in flight ends first (sessao_passo only
  // releases the e-mail thread with fioVivo at 0): two threads never write the tokens at
  // the same time.
  codigo[0] = 0;
  estado = SES_EMAIL;
  emailPedido = 1;
  sessao_passo(0);
}

const char *sessao_erro_email(void) { return erroEmail; }

static void soltar(void *(*rotina)(void *)) {
  if (fioVivo) return;
  passoPronto = 0;
  if (pthread_create(&fio, NULL, rotina, NULL) == 0) {
    pthread_detach(fio);
    fioVivo = 1;
  } else {
    snprintf(erro, sizeof erro, "sem fio para falar com o servidor");
    estado = SES_ERRO;
  }
}

void sessao_iniciar(void) {
  char *buf, *l1, *l2, *l3;
  { char *m = dados_ler(ARQ_LOCAL);
    modoLocal = m && m[0] == '1';
    free(m); }
  buf = dados_ler(ARQ_SESSAO);
  if (!buf) {
    if (modoLocal) printf("[sessao] modo local (sem conta)\n");
    return;
  }
  l1 = buf;
  l2 = strchr(l1, '\n');
  if (l2) { *l2++ = 0; l3 = strchr(l2, '\n'); if (l3) *l3++ = 0; } else l3 = NULL;
  snprintf(acesso, sizeof acesso, "%s", l1);
  snprintf(renovar, sizeof renovar, "%s", l2 ? l2 : "");
  anonima = (l3 && atoi(l3) == 1);
  free(buf);
  // A HALF SESSION never becomes a state (#223): truncated file, a token that is not a JWT,
  // or an account with no `sub`. It is discarded from memory and disk and falls to the
  // login screen. Before, the app came up "logged in" without an account, and the screen
  // stayed blank until the person cleared the data.
  lerJwt(acesso);
  if (acesso[0] && (!jwtValido(acesso) || (!anonima && !sub[0]))) {
    printf("[sessao] sessao gravada invalida: descartada, indo para o login\n");
    limpar();
    dados_apagar(ARQ_SESSAO);
    return;
  }
  // A saved anonymous session does NOT count as an account: it exists only as a step to
  // request the code, and treating it as "logged in" would make the app skip the login
  // screen and then fail every sync with 401 without explaining anything.
  if (acesso[0] && !anonima) {
    estado = SES_LOGADO;
    printf("[sessao] sessao restaurada (%s)\n", sub[0] ? sub : "sem sub");
    // An account wins over a leftover local-mode flag (both can only coexist after a crash
    // between the sign-in and the flag being cleared).
    if (modoLocal) sessao_sair_local();
  } else if (modoLocal) printf("[sessao] modo local (sem conta)\n");
}

int sessao_local(void) { return modoLocal; }
int sessao_dentro(void) { return modoLocal || sessao_logada(); }
void sessao_entrar_local(void) {
  sessao_cancelar();   // the QR poll stops asking the server
  modoLocal = 1;
  dados_gravar(ARQ_LOCAL, "1\n");
  dados_sincronizar_logo();
  printf("[sessao] modo local ligado\n");
}
void sessao_sair_local(void) {
  if (!modoLocal) return;
  modoLocal = 0;
  dados_apagar(ARQ_LOCAL);
  printf("[sessao] modo local desligado\n");
}

SesEstado   sessao_estado(void)   { return estado; }
// Having an account is a matter of the TOKEN, not of the screen state: if the person opens
// the login screen while logged in and the attempt fails, the state becomes SES_ERRO but
// the previous session is still good. Tying this to the state would log someone out
// because of an error that did not touch their session.
int sessao_logada(void) {
  int r;
  pthread_mutex_lock(&tokTrava);
  r = acesso[0] != 0 && !anonima;
  pthread_mutex_unlock(&tokTrava);
  return r;
}
const char *sessao_codigo(void)   { return codigo; }
const char *sessao_url_login(void){ return urlLogin; }
const char *sessao_erro(void)     { return erro; }
// Pointer without a lock, on purpose (~30 callers): `sub` only changes when the ACCOUNT
// changes (login/exit, in the main loop). A renewal for the same user does not rewrite
// the text (see lerJwt).
const char *sessao_usuario(void)  { return sub; }
// "" for an anonymous session, on purpose: see the note in sessao.h.
// Whoever calls it is a work thread (recomenda, avisos, atividade) and may be on the
// network: the renewal runs HERE, in the thread of whoever asked, without tokTrava held.
// Never call it with another module's lock held (see the order rule above).
int sessao_token_copiar(char *dst, size_t n) {
  int tem, precisa, st = 0;
  if (!dst || !n) return 0;
  dst[0] = 0;
  pthread_mutex_lock(&tokTrava);
  precisa = acesso[0] != 0 && !anonima && vencidoEm(60);
  pthread_mutex_unlock(&tokTrava);
  if (precisa && renovarToken(NULL, 60, &st) <= 0) return 0;
  pthread_mutex_lock(&tokTrava);
  tem = acesso[0] != 0 && !anonima;
  snprintf(dst, n, "%s", tem ? acesso : "");
  pthread_mutex_unlock(&tokTrava);
  return tem && dst[0];
}

int sessao_identidade_local_copiar(char *usuario, size_t nUsuario, char *jwt, size_t nJwt) {
  if (!usuario || !nUsuario || !jwt || !nJwt) return 0;
  usuario[0] = jwt[0] = 0;
  pthread_mutex_lock(&tokTrava);
  int tem = !anonima && acesso[0] && sub[0] && strlen(sub) < nUsuario && strlen(acesso) < nJwt;
  if (tem) {
    snprintf(usuario, nUsuario, "%s", sub);
    snprintf(jwt, nJwt, "%s", acesso);
  }
  pthread_mutex_unlock(&tokTrava);
  return tem;
}

void sessao_token_recusado(const char *tok) {
  int st = 0;
  if (!tok || !*tok) return;
  pthread_mutex_lock(&tokTrava);
  if (!strcmp(tok, acesso)) invalidarPerfil();
  pthread_mutex_unlock(&tokTrava);
  renovarToken(tok, 30, &st);
}

void sessao_login_comecar(void) {
  if (!nuvem_pronta()) {
    snprintf(erro, sizeof erro, "app sem configuracao de servidor");
    estado = SES_ERRO;
    return;
  }
  if (estado == SES_PEDINDO || estado == SES_AGUARDANDO || estado == SES_TROCANDO ||
      estado == SES_EMAIL || emailPedido) return;
  erro[0] = 0;
  codigo[0] = 0;
  estado = SES_PEDINDO;
  loginComecouMs = 0;
  soltar(fioPedir);
}

void sessao_passo(unsigned agoraMs) {
  if (fioVivo && passoPronto) { fioVivo = 0; passoPronto = 0; }
  if (fioVivo) return;
  if (emailPedido) {
    emailPedido = 0;
    // A QR thread that ended after the request may have changed the state.
    if (sessao_logada() && estado == SES_LOGADO) {
      apagar(emailPend, sizeof emailPend); apagar(senhaPend, sizeof senhaPend);
      return;
    }
    estado = SES_EMAIL;
    soltar(fioEmail);
    if (!fioVivo) {
      apagar(emailPend, sizeof emailPend); apagar(senhaPend, sizeof senhaPend);
      snprintf(erroEmail, sizeof erroEmail, "%s", i18n("O servidor da conta Nuvio não respondeu. Tente de novo em alguns minutos."));
      estado = SES_DESLOGADO;
    }
    return;
  }

  if (estado == SES_AGUARDANDO) {
    if (!loginComecouMs) loginComecouMs = agoraMs;
    if (agoraMs - loginComecouMs > LOGIN_LIMITE_MS) {
      snprintf(erro, sizeof erro, "o código expirou");
      estado = SES_ERRO;
      codigo[0] = 0;
      return;
    }
    if (agoraMs >= proximoPoll) {
      proximoPoll = agoraMs + pollMs;
      soltar(fioPoll);
    }
  }
}

int sessao_ocupada(void) { return fioVivo || emailPedido; }

void sessao_cancelar(void) {
  if (estado == SES_PEDINDO || estado == SES_AGUARDANDO ||
      estado == SES_TROCANDO || estado == SES_ERRO) {
    codigo[0] = 0;
    erro[0] = 0;
    estado = sessao_logada() ? SES_LOGADO : SES_DESLOGADO;
  }
}

void sessao_sair(void) {
  pthread_mutex_lock(&tokTrava);
  limpar();
  dados_apagar(ARQ_SESSAO);
  pthread_mutex_unlock(&tokTrava);
  codigo[0] = 0;
  erro[0] = 0;
  estado = SES_DESLOGADO;
  printf("[sessao] sessao encerrada e apagada do disco\n");
}
