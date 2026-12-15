void servidores_esquecer_todos(void);   // servidores.c: wipe every profile's token
#include "sync.h"
#include <time.h>
#include "sessao.h"
#include "addonslocal.h"
#include "nuvem.h"
#include "perfis.h"
#include "perfisessao.h"
#include "perfilinfantil.h"
#include "agenda.h"
#include "lembrete.h"
#include "dados.h"
#include "addons.h"
#include "plugins.h"
#include "debrid.h"
#include "stalker.h"
#include "xtream.h"
#include "iptvfontes.h"
#include "m3u.h"
#include "colecoes.h"
#include "colfileiras.h"
#include "contalib.h"
#include "visto.h"
#include "salvosorg.h"
#include "salvos.h"
#include "mapa.h"
#include "recomenda.h"
#include "fontepref.h"
#include "fontevolta.h"
#include "legmemoria.h"
#include "audiomemoria.h"
#include "buscasrec.h"
#include "trakt.h"
#include "traktauth.h"
#include "catalogo.h"
#include "vistoep.h"
#include "progresso.h"
#include "perfilcont.h"
#include "psparede.h"
#include "syncprog.h"
#include "contapend.h"
#include "ajustes.h"
#include "idioma.h"
#include "catordem.h"
#include "catordemcache.h"
#include "contacache.h"
#include "descoberta.h"
#include "simkl.h"
#include "homeestado.h"
#include "cachearte.h"
#include "extras.h"
#include "arteescolha.h"
#include "guia.h"
#include "js.h"
#include "jsw.h"
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <pthread.h>
#include <dirent.h>
#include <errno.h>
#include <sys/stat.h>

#define SY_ADD_MAX   128   // o mesmo teto de ADD_MAX (addons.c)
// Account URL read BEFORE it fits in AddonRemoto: larger than the limit on purpose, so the
// log reports the real size instead of "did not fit".
#define SY_URL_LEITURA (NV_ADDON_URL_MAX * 8)   // 16 KB: URL grande vira apelido (addonurl.h, #203)

static pthread_t fio;
static int fioVivo, fioPronto;
// HANDOFF OF THE SYNC THREAD TO THE MAIN THREAD (#203). `fioPronto` and `addonsCedo` are gates:
// the thread fills buffers (catHomeBlob, colBlob, addonsRem...) and ONLY AFTER THAT raises the gate;
// the main thread sees the gate and consumes/frees the buffers. Plain writes and reads do not
// guarantee that order on the TV's ARM (nor for the compiler): the main thread could see the gate
// before the pointers and call free() on an old value. Release on the write, acquire on the read.
// TSAN pointed at the gate (sync.c:1249 x 1485) and, through it, at the fields it protects
// (cicloInterrompido at 1499).
//
// What stays without a barrier, on purpose, is documented: `estado`, `fioVivo` and `perfilAplicado`
// read by the discovery thread (esperaAddonsDaConta -> sync_estado/sync_perfil_pronto) are polling
// integers, re-read on every wait loop; no pointer comes out of them.
#define PRONTO_PUBLICAR(v, x) __atomic_store_n(&(v), (x), __ATOMIC_RELEASE)
#define PRONTO_LER(v)         __atomic_load_n(&(v), __ATOMIC_ACQUIRE)
static SyncEstado estado = SYNC_PARADO;
// Summaries with numbers do NOT store the ready text: the language can change after the cycle
// (Settings) and the line would stay in the language of the moment it synced (#312, in Portuguese
// with the app in English). They store the data; sync_resumo() builds and translates on every read.
// Type RES_FIXO = fixed phrase in `fixo`.
//
// WRITTEN BY THE CYCLE THREAD, READ ON THE SCREEN (settings screen): everything under resumoTrava,
// and sync_resumo() takes a full copy before building the line. Without this the screen read the new
// type with the old numbers, or the phrase in the middle of a snprintf. tests/sync_resumo_corrida.sh.
enum { RES_FIXO, RES_FORA_COPIA, RES_FORA_SEM, RES_CICLO };
typedef struct {
  int  tipo, http, trakt, pend, n[5];
  char data[32];
  char fixo[220];
} SyncResumo;
static SyncResumo resumoDados = { .tipo = RES_FIXO, .fixo = "sem sincronizar" };
static pthread_mutex_t resumoTrava = PTHREAD_MUTEX_INITIALIZER;
static void resumoPublicar(const SyncResumo *r) {
  pthread_mutex_lock(&resumoTrava); resumoDados = *r; pthread_mutex_unlock(&resumoTrava);
}
static void resumoFixo(const char *frase) {
  SyncResumo r;
  memset(&r, 0, sizeof r);
  r.tipo = RES_FIXO;
  snprintf(r.fixo, sizeof r.fixo, "%s", frase);
  resumoPublicar(&r);
}
static unsigned ultimoOk;
static int sujoProgresso, sujoAjustes;
static int addonsPerfilCiclo;
#define SY_ADD_PREFIXO "conta-addons-pend-"

static AddonRemoto addonsRem[SY_ADD_MAX];
static int nAddonsRem, temAddonsRem;
// Addons ready BEFORE the end of the cycle. See the early publication in sync_passo. `volatile`
// because the writer is the sync thread and the reader is the main thread, and the barrier here is the
// same one `fioPronto` has always been: the value is only set AFTER the buffer is full.
static int addonsCedo;   // PRONTO_PUBLICAR/PRONTO_LER, ver fioPronto
// Ready progress does not wait for the library, collections or credentials. The syncprog box belongs
// to the main thread after this publication; running keeps the count in the cycle itself and does not
// read it again while it is being consumed.
static int progressoCedo;
static int progressoAplicadoCedo; // main thread only: re-evaluate if the account settings change
// Order and collections do not depend on the progress or the uploads of this cycle. The two bodies stop
// belonging to the thread after this gate; no push reads them. Home readiness is distinct from the full
// cycle being applied.
static int estruturaCedo, estruturaAplicada, estruturaPerfilAplicado;
static NvPerfilSessao estruturaSessaoAplicada;

static char traktTok[300];
static int  temTraktRem;

// Service keys that the account stores and the app used to read from the owner's file.
// MEASURED on the real account: the providers present are animeskip, debrid:*, introdb, mdblist and tmdb,
// and there is NO "trakt". The trakt reader stays here because the RPC is the same and the line appears
// as soon as the web app writes it.
static char tmdbKey[120], mdbKey[120];
static int  temTmdb, temMdb;
static DebridConta debridDoCiclo;
static int temDebridRem;


// Counts from the last cycle, so the summary on the settings screen can tell the truth instead of
// "synced" without qualification. Views and library are no longer ONLY counts: see the large note in the
// "read only" section.
static int cVistos, cBiblio, cColecoes, temAjustesPerfil, temCatHome;

// Raw profile settings blob, waiting to be applied on the main thread, and, since the settings push (#85),
// SAVED after that: it is the BASE of the merge that goes up. See ajustes_mesclar_blob.
// `aplicarAjustes` starts on: at startup there is no local change to preserve, and that is when the account
// has to win.
//
// ALLOCATED, not a fixed vector. MEASURED on the TV with a real account: the blob did not fit in 4096 bytes
// and the app refused to apply it. The refusal was right (applying half the options would bring half the
// account and half the defaults), but the effect was that the feature simply did not work. The web app stores
// far more keys in the same object than this app knows, and choosing a ceiling here means choosing an account
// that will not work.
static char *ajustesBlob;
// Goes up on each new blob in ajustesBlob. "New blob" used to mean the POINTER changed, and the next profile's
// blob, of the same size, landed on the address that sync_reaplicar_ajustes had just released (#378, review).
static unsigned ajustesBlobGeracao;
// WHICH PROFILE the blob belongs to (#378, review): the cycle of the previous profile can deliver its blob AFTER
// the switch (sync_reaplicar_ajustes has already released the old one).
static int ajustesBlobPerfil = -1;
static int  temAjustesBlob;
static int  aplicarAjustes = 1;
// No local/default upload until the main thread has restored this login.
static int ajustesRestaurando = 1;
// Detect file-backed edits without building the full account JSON on the UI.
static unsigned long long ajustesUltimoLocal;
static int ajustesTemLocal;
static void ajustesDetectarMudancas(void) {
  if (__atomic_load_n(&ajustesRestaurando, __ATOMIC_ACQUIRE)) return;
  unsigned long long hash = ajustes_sync_hash();
  if (ajustesTemLocal && hash != ajustesUltimoLocal) sync_proteger_ajustes_locais();
  ajustesUltimoLocal = hash; ajustesTemLocal = 1;
}
// Flag on disk: the person already changed settings on this TV after the last sync_reaplicar_ajustes. Without
// it, EVERY startup began with aplicarAjustes=1 and the account's blob (still without the local changes pending
// upload) overwrote ajustes.txt. See sync_proteger_ajustes_locais.
#define SY_AJUSTES_LOCAIS "ajustes-locais.txt"

static void carregarProtecaoAjustes(void) {
  static int ja = 0;
  char *t;
  if (ja) return;
  ja = 1;
  t = dados_ler(SY_AJUSTES_LOCAIS);
  if (t && t[0] == '1') {
    aplicarAjustes = 0;
    __atomic_store_n(&ajustesRestaurando, 0, __ATOMIC_RELEASE);
    sujoAjustes = 1;
    printf("[sync] ajustes locais protegidos: blob da conta nao reaplica neste arranque\n");
    fflush(stdout);
  }
  free(t);
}

// The order of the home rows, raw, also waiting for the main thread. It is not counted like the other read-only
// surfaces: it is the person's home, and until now the answer arrived, became a number in the summary and was
// thrown away.
static char *catHomeBlob;
static int   temCatHomeBlob;
// The order cache is per profile. When the person switches profile, the previous order has to leave before the
// new one enters; when the app updates, it enters before the first network response.
static int catordemCachePerfil = -1;
// Which profile the cycle in the air belongs to, and what it left pending. See sync_iniciar (request while the
// thread is alive) and sync_passo (repetition on finish).
static int perfilDoCiclo, cicloInterrompido, pedidoComFioVivo;
// De qual perfil e o ultimo ciclo COMPLETO aplicado em sync_passo (0 = nenhum
// desde a ultima troca). Ver sync_perfil_pronto.
static int perfilAplicado;
static char *colBlob;       // sync_pull_collections, lido por colecoes.c no fio principal
static int   temColBlob;
// sync_pull_library and sync_pull_watched_items, raw, read by contalib.c on the main thread. Keeping the body
// instead of counting it is the fix for this issue: both responses used to be released after being counted.
static char *bibBlob;
static int   temBibBlob;
static char *vistosBlob;
static int   temVistosBlob;

// ACCOUNT SERVER DOWN (#215, 02/10/2026: api.nuvio.tv at 504/502). The thread writes the "Ciclo" variables;
// sync_passo publishes them to the others when the cycle is applied, through the same `fioPronto` gate the rest uses.
//   foraCiclo: HTTP of the first TRANSIENT failure of this cycle (-1 = no response, 0 = the server answered);
//   copiaCiclo: how many surfaces came from the local copy (contacache.c);
//   copiaQuandoCiclo: when the copy is from (the addons one, if used).
static int  foraCiclo, copiaCiclo;
// The ADDONS of this cycle: 0 = came from the account, 1 = from the copy, 2 = failed with no copy. Separate from
// foraCiclo because a 429 only on the catalog order does not leave the home without any addon, and the island
// notice is about addons.
static int  addonsCiclo, addonsFora;
// What puxarAddons returned in THIS cycle (1 = the account answered). A 4xx does not bring the cycle down, so
// `estado` does not say whether the list arrived; the button of #360 has to know, so as not to say "up to date"
// about a read that failed.
static int  addonsLidosCiclo;
static long copiaQuandoCiclo;
static int  foraHttp, usandoCopia;
static long copiaQuando;
// HTTP status of the last puxarBlob (-2 when it did not even ask: RPC missing).
static int  ultimoSt;
static char usuarioDoCiclo[80];
static char tokenDoCiclo[3000];
static unsigned copiaGeracaoDoCiclo;
static NvPerfilSessao sessaoDoCiclo;

static int contaDoCicloAtual(void) {
  return sessao_logada() && !strcmp(usuarioDoCiclo, sessao_usuario()) &&
         copiaGeracaoDoCiclo == contacache_geracao();
}
static int perfilDoCicloAtual(void) {
  return contaDoCicloAtual() && perfilDoCiclo == perfis_ativo() &&
         nv_perfil_sessao_atual(sessaoDoCiclo);
}

// The worker keeps the identity captured before dispatch. Resolving a live
// JWT here could send an old profile's settings under a newly logged-in user.
static char *pedidoDoCiclo(const char *nome, const char *corpo, int tabela, int *st) {
  char *r;
  char usuario[80], token[3000];
  int status = 0;
  if (st) *st = 0;
  // Empty token still reaches the transport: offline fixtures inject HTTP
  // status there, and a real server answers 401 instead of looking offline.
  if (!perfilDoCicloAtual()) return NULL;
  r = tabela ? nuvem_tabela(nome, corpo, tokenDoCiclo, &status)
             : nuvem_rpc_com(nome, corpo, tokenDoCiclo, &status);
  // One renewal remains possible, but only for this unchanged session. The
  // renewal API itself refuses a token belonging to a superseded login.
  if (status == 401 && perfilDoCicloAtual()) {
    sessao_token_recusado(tokenDoCiclo);
    if (sessao_identidade_local_copiar(usuario, sizeof usuario, token, sizeof token) &&
        !strcmp(usuario, usuarioDoCiclo) && perfilDoCicloAtual()) {
      snprintf(tokenDoCiclo, sizeof tokenDoCiclo, "%s", token);
      free(r);
      r = tabela ? nuvem_tabela(nome, corpo, tokenDoCiclo, &status)
                 : nuvem_rpc_com(nome, corpo, tokenDoCiclo, &status);
    }
    memset(token, 0, sizeof token);
  }
  if (!perfilDoCicloAtual()) { free(r); return NULL; }
  if (st) *st = status;
  return r;
}

static char *rpcDoCiclo(const char *nome, const char *corpo, int *st) {
  return pedidoDoCiclo(nome, corpo, 0, st);
}

static char *tabelaDoCiclo(const char *nome, const char *consulta, int *st) {
  return pedidoDoCiclo(nome, consulta, 1, st);
}

// #360 ONE WAY ONLY: the local pending edit of addons no longer exists. Nothing in this version writes or sends
// conta-addons-pend-*.txt. Files written by the previous version (of ALL accounts/profiles, including the
// interrupted temporaries) are deleted on the first run, without ever being sent. One sweep per process is enough:
// nobody recreates them anymore.
static void addonsEsquecer(void) {
  static int migrado;
  DIR *d;
  struct dirent *e;
  const char *pasta;
  if (migrado) return;
  pasta = dados_dir();
  if (!pasta || !*pasta) return;   // no directory yet: try again on the next call
  migrado = 1;
  if ((d = opendir(pasta)) != NULL) {
    while ((e = readdir(d)) != NULL) {
      const char *nome = e->d_name, *s;
      if (strncmp(nome, SY_ADD_PREFIXO, sizeof SY_ADD_PREFIXO - 1)) continue;
      s = nome + sizeof SY_ADD_PREFIXO - 1;
      while ((*s >= '0' && *s <= '9') || (*s >= 'a' && *s <= 'f')) s++;
      if (s == nome + sizeof SY_ADD_PREFIXO - 1 || strncmp(s, "-p", 2)) continue;
      s += 2;
      char *fim;
      long perfil = strtol(s, &fim, 10);
      if (perfil < 1 || perfil > 32 ||
          (strcmp(fim, ".txt") && strcmp(fim, ".txt.tmp"))) continue;
      if (!dados_apagar(nome)) printf("[sync] nao foi possivel apagar pendencia de addons na migracao\n");
    }
    closedir(d);
  } else {
    printf("[sync] nao foi possivel conferir pendencias de addons na migracao\n");
  }
}

static void falhaServidor(int st) { if (!foraCiclo) foraCiclo = st ? st : -1; }

static void avisoCopia(const char *sup, int st, long quando) {
  char d[32];
  contacache_data(quando, d, sizeof d);
  if (st) printf("[sync] servidor da conta indisponivel (HTTP %d): usando a copia de %s (%s)\n",
                 st, d, sup);
  else    printf("[sync] servidor da conta indisponivel (sem resposta): usando a copia de %s (%s)\n",
                 d, sup);
  fflush(stdout);
}

static void avisoSemCopia(const char *sup, int st) {
  if (st) printf("[sync] servidor da conta indisponivel (HTTP %d) e nenhuma copia de %s neste aparelho\n",
                 st, sup);
  else    printf("[sync] servidor da conta indisponivel (sem resposta) e nenhuma copia de %s neste aparelho\n",
                 sup);
  fflush(stdout);
}

// ---------------------------------------------------------------- utilitarios

static int ok2xx(const char *r, int st) { return r && st >= 200 && st < 300; }

// ---------------------------------------------------------------- addons

// Destination and long-URL buffer belong to the caller. The drawing thread
// can restore B's cache while A's account worker still owns its staged reply.
static int lerAddonsPara(const char *r, AddonRemoto *saida, char *url) {
  const char *p;
  int k = 0, fora = 0;
  for (p = js_raiz_array(r); p && k < SY_ADD_MAX; p = js_prox(js_fim(p))) {
    const char *f = js_fim(p);
    char b[16];
    memset(&saida[k], 0, sizeof saida[k]);
    if (!js_texto(p, f, "url", url, SY_URL_LEITURA)) continue;
    js_texto(p, f, "name", saida[k].nome, sizeof saida[k].nome);
    // A URL THAT DOES NOT FIT DOES NOT GO IN CUT (#201). js_texto silently truncates at the destination size, and this
    // is where the Comet URL (870) turned into 599: the addon received half a configuration and answered as if it were
    // valid. #203: one longer than NV_ADDON_URL_MAX (AIOLists has 2 to 8 KB) becomes an alias; it only disappears when it
    // passes the 16 KB of the read or the table fills up.
    if (strlen(url) >= SY_URL_LEITURA - 1 ||
        !nv_addon_url_guardar(saida[k].nome, url, saida[k].url, sizeof saida[k].url)) {
      fora++; continue;
    }
    // #360: the account may bring the SAME addon twice (inheritance from the time when the TV's push duplicated its list).
    // Dedupe by the addon key (nv_addon_chave, addonurl.h; B4: large URL and case-insensitive host): the first occurrence
    // stays, with the exact URL the account sent.
    { int i; char base[NV_ADDON_URL_MAX], bi[NV_ADDON_URL_MAX];
      nv_addon_chave(saida[k].url, base, sizeof base);
      if (!base[0]) continue;
      for (i = 0; i < k; i++) {
        nv_addon_chave(saida[i].url, bi, sizeof bi);
        if (!strcmp(bi, base)) break;
      }
      if (i < k) continue;
    }
    // Missing counts as ON: that is how the web reads it, and an addon that disappears because of a field the server did
    // not send is worse than one extra.
    saida[k].ativo = js_bruto(p, f, "enabled", b, sizeof b)
                         ? (strcmp(b, "false") != 0) : 1;
    k++;
  }
  // THE CEILING WAS CUTTING SILENTLY (#203): the loop stops at SY_ADD_MAX without counting the rest. Counting here
  // leaves a trace in the log that the TV ended up with FEWER addons than the account: the difference between "the
  // account changed" and "it did not fit".
  for (; p; p = js_prox(js_fim(p))) {
    const char *f = js_fim(p);
    if (js_texto(p, f, "url", url, SY_URL_LEITURA)) fora++;
  }
  if (fora) printf("[sync] addons: %d da conta ficaram de fora (maximo %d, ou URL grande demais)\n",
                   fora, SY_ADD_MAX);
  return k;
}

static int lerAddons(const char *r) {
  static char url[SY_URL_LEITURA]; // worker-only staging
  return lerAddonsPara(r, addonsRem, url);
}

// The applied list is kept separate from the received response: only applying confirms the snapshot. At boot, it
// restores before the network; equal pulls preserve the probes.
static int addonsListaIgual(const AddonRemoto *a, int na, const AddonRemoto *b, int nb) {
  int i;
  if (na != nb) return 0;
  for (i = 0; i < na; i++) {
    char ua[NV_ADDON_URL_MAX], ub[NV_ADDON_URL_MAX];
    nv_addon_base(a[i].url, ua, sizeof ua);
    nv_addon_base(b[i].url, ub, sizeof ub);
    if (strcmp(ua, ub) || !!a[i].ativo != !!b[i].ativo) return 0;
  }
  return 1;
}
static pthread_mutex_t addonsToggleTrava = PTHREAD_MUTEX_INITIALIZER;

static int addonsAchar(const AddonRemoto *lista, int n, const char *url) {
  char key[NV_ADDON_URL_MAX], other[NV_ADDON_URL_MAX];
  nv_addon_chave(url, key, sizeof key);
  for (int i = 0; i < n; i++) {
    nv_addon_chave(lista[i].url, other, sizeof other);
    if (!strcmp(key, other)) return i;
  }
  return -1;
}

static void addonsGuardar(const char *superficie, const AddonRemoto *lista, int n,
                          int perfil, const char *usuario, unsigned geracao) {
  Jsw w;
  jsw_iniciar(&w); jsw_arr_ini(&w);
  for (int i = 0; i < n; i++) {
    const char *longa = nv_longa_bruto(lista[i].url);
    jsw_obj_ini(&w);
    jsw_cs(&w, "url", longa ? longa : lista[i].url);
    jsw_cs(&w, "name", lista[i].nome);
    jsw_cb(&w, "enabled", lista[i].ativo);
    jsw_obj_fim(&w);
  }
  jsw_arr_fim(&w);
  const char *txt = jsw_texto_final(&w);
  if (txt) contacache_gravar_geracao(superficie, perfil, usuario, txt, geracao);
  jsw_livre(&w);
}

// Pending flags are durable, account/profile scoped, and never change membership.
static void addonsEnviarToggles(const AddonRemoto *remotos, int nr) {
  AddonRemoto *pend = calloc(SY_ADD_MAX, sizeof *pend);
  char *url = malloc(SY_URL_LEITURA);
  char *saved;
  struct timespec agora;
  clock_gettime(CLOCK_MONOTONIC, &agora);
  long long fim = (long long)agora.tv_sec * 1000 + agora.tv_nsec / 1000000 + 2000;
  if (!pend || !url) { free(pend); free(url); return; }
  pthread_mutex_lock(&addonsToggleTrava);
  saved = contacache_ler(CC_ADDONS_TOGGLES, perfilDoCiclo, usuarioDoCiclo, NULL);
  pthread_mutex_unlock(&addonsToggleTrava);
  int n = saved ? lerAddonsPara(saved, pend, url) : 0;
  for (int i = 0; i < n && perfilDoCicloAtual(); i++) {
    clock_gettime(CLOCK_MONOTONIC, &agora);
    long long restante = fim - ((long long)agora.tv_sec * 1000 + agora.tv_nsec / 1000000);
    // Whole seconds also bound the WGT adapter, whose timeout uses seconds.
    if (restante < 1000) break;
    // A row the account no longer has needs no write: the pull removes it.
    int j = addonsAchar(remotos, nr, pend[i].url);
    if (j < 0) { pend[i].url[0] = 0; continue; }
    // Casa (2026-12-12): the exact remote URL, only URL escaped. Quotes belong to in.(...) and or=(...): after a
    // plain eq. PostgREST takes them as part of the value, so no row matched and the answer was 200 with [].
    char escaped[SY_URL_LEITURA * 3], dono[240], query[SY_URL_LEITURA * 3 + 400];
    const char *longa = nv_longa_bruto(remotos[j].url);
    nuvem_url_escapar(longa ? longa : remotos[j].url, escaped, sizeof escaped);
    nuvem_url_escapar(perfis_dono(), dono, sizeof dono);
    snprintf(query, sizeof query, "user_id=eq.%s&profile_id=eq.%d&url=eq.%s",
             dono, addonsPerfilCiclo, escaped);
    int st = 0;
    char *r = nuvem_addon_alternar(query, pend[i].ativo, tokenDoCiclo,
                                   (unsigned)(restante / 1000) * 1000, &st);
    if (ok2xx(r, st) && perfilDoCicloAtual() && js_raiz_array(r) &&
        strchr(js_raiz_array(r), '{')) pend[i].url[0] = 0;
    free(r);
  }
  int restantes = 0;
  for (int i = 0; i < n; i++)
    if (pend[i].url[0]) pend[restantes++] = pend[i];
  pthread_mutex_lock(&addonsToggleTrava);
  char *current = contacache_ler(CC_ADDONS_TOGGLES, perfilDoCiclo, usuarioDoCiclo, NULL);
  if (saved && current && !strcmp(saved, current) && perfilDoCicloAtual())
    addonsGuardar(CC_ADDONS_TOGGLES, pend, restantes, perfilDoCiclo,
                  usuarioDoCiclo, copiaGeracaoDoCiclo);
  free(current);
  pthread_mutex_unlock(&addonsToggleTrava);
  free(saved); free(pend); free(url);
}

static AddonRemoto addonsTogglesRem[SY_ADD_MAX];
static int nAddonsTogglesRem;

// --- Casa (2026-12-12): ADDONS EDITED ON THIS TV ------------------------------------------
// A journal of single edits, not a list: a.ativo 1 = `a.url` must exist (in the place of `de`
// when there is one), 0 = `a.url` must not exist. An edit only leaves the journal when a READ of
// the account already shows it, so nothing depends on guessing whether a write got there, and a
// row is never posted twice. Membership of everything else stays the account's (#360).
#define SY_ED_MAX 32
typedef struct { AddonRemoto a; char de[NV_ADDON_URL_MAX]; } AddonEdicao;

static int edicoesLer(int perfil, const char *usuario, AddonEdicao *ed) {
  char *c = contacache_ler(CC_ADDONS_EDICOES, perfil, usuario, NULL), *u = malloc(SY_URL_LEITURA), b[16];
  const char *p = c && u ? js_raiz_array(c) : NULL;
  int n = 0;
  for (; p && n < SY_ED_MAX; p = js_prox(js_fim(p))) {
    const char *f = js_fim(p);
    memset(&ed[n], 0, sizeof ed[n]);
    js_texto(p, f, "name", ed[n].a.nome, sizeof ed[n].a.nome);
    if (!js_texto(p, f, "url", u, SY_URL_LEITURA) ||
        !nv_addon_url_guardar(ed[n].a.nome, u, ed[n].a.url, sizeof ed[n].a.url)) continue;
    // Without its old address a change would turn into a new row beside the old one.
    if (js_texto(p, f, "from", u, SY_URL_LEITURA) && u[0] &&
        !nv_addon_url_guardar(ed[n].a.nome, u, ed[n].de, sizeof ed[n].de)) continue;
    ed[n].a.ativo = !(js_bruto(p, f, "enabled", b, sizeof b) && !strcmp(b, "false"));
    n++;
  }
  free(c); free(u);
  return n;
}
static const char *urlInteira(const char *url) {
  const char *longa = nv_longa_bruto(url);
  return longa ? longa : url;
}
static int edicoesGravar(int perfil, const char *usuario, const AddonEdicao *ed, int n, unsigned geracao) {
  Jsw w;
  int ok;
  jsw_iniciar(&w); jsw_arr_ini(&w);
  for (int i = 0; i < n; i++) {
    jsw_obj_ini(&w);
    jsw_cs(&w, "url", urlInteira(ed[i].a.url));
    jsw_cs(&w, "name", ed[i].a.nome);
    if (ed[i].de[0]) jsw_cs(&w, "from", urlInteira(ed[i].de));
    jsw_cb(&w, "enabled", ed[i].a.ativo);
    jsw_obj_fim(&w);
  }
  jsw_arr_fim(&w);
  ok = jsw_texto_final(&w) && contacache_gravar_geracao(CC_ADDONS_EDICOES, perfil, usuario, jsw_texto_final(&w), geracao);
  jsw_livre(&w);
  return ok;
}
// The list as it must look with the journal on top of it.
static int edicoesAplicar(const AddonEdicao *ed, int ne, AddonRemoto *l, int n) {
  for (int e = 0; e < ne; e++) {
    int i = addonsAchar(l, n, ed[e].a.url), d = ed[e].de[0] ? addonsAchar(l, n, ed[e].de) : -1, fora = -1;
    if (!ed[e].a.ativo) fora = i;
    else if (i >= 0) fora = d != i ? d : -1;       // the new one is there: only the old one leaves
    else if (d >= 0) memcpy(l[d].url, ed[e].a.url, sizeof l[d].url);
    else if (n < SY_ADD_MAX) l[n++] = ed[e].a;
    if (fora >= 0) { memmove(&l[fora], &l[fora + 1], (size_t)(n - fora - 1) * sizeof *l); n--; }
  }
  return n;
}
static int edicaoRefletida(const AddonEdicao *ed, const AddonRemoto *l, int n) {
  int i = addonsAchar(l, n, ed->a.url);
  if (!ed->a.ativo) return i < 0;
  if (i < 0) return 0;
  int d = ed->de[0] ? addonsAchar(l, n, ed->de) : -1;
  return d < 0 || d == i;
}
// Worker: compares the journal with the rows just read and writes what is missing. Returns 1 when
// it wrote something, and then the caller reads the account again.
// `podeCriar` = 0 in the second round: a row just created is never created again, even if the reading came late.
static int edicoesEnviar(const char *resposta, int podeCriar) {
  AddonEdicao *ed = calloc(SY_ED_MAX, sizeof *ed);
  char *escapada = malloc(SY_URL_LEITURA * 3), *consulta = malloc(SY_URL_LEITURA * 3 + 400);
  char dono[240];
  const char *p;
  int n = 0, k = 0, escreveu = 0, ordem = -1, recusadas = 0;
  unsigned char recusada[SY_ED_MAX] = { 0 };
  if (!ed || !escapada || !consulta) { free(ed); free(escapada); free(consulta); return 0; }
  pthread_mutex_lock(&addonsToggleTrava);
  if (perfilDoCicloAtual()) n = edicoesLer(addonsPerfilCiclo, usuarioDoCiclo, ed);
  for (int e = 0; e < n; e++)                     // an empty answer proves no removal
    if (!edicaoRefletida(&ed[e], addonsRem, nAddonsRem) || (!nAddonsRem && !ed[e].a.ativo)) {
      if (k != e) ed[k] = ed[e];
      k++;
    }
  if (k < n) edicoesGravar(addonsPerfilCiclo, usuarioDoCiclo, ed, k, copiaGeracaoDoCiclo);
  pthread_mutex_unlock(&addonsToggleTrava);
  for (p = k ? js_raiz_array(resposta) : NULL; p; p = js_prox(js_fim(p))) {
    int o = (int)js_num(p, js_fim(p), "sort_order", -1);
    if (o > ordem) ordem = o;
  }
  nuvem_url_escapar(perfis_dono(), dono, sizeof dono);
  for (int e = 0; e < k && perfilDoCicloAtual(); e++) {
    int i = addonsAchar(addonsRem, nAddonsRem, ed[e].a.url);
    int d = ed[e].de[0] ? addonsAchar(addonsRem, nAddonsRem, ed[e].de) : -1, st = 0, alvo;
    const char *metodo;
    char *r;
    Jsw w;
    if (!ed[e].a.ativo)  { metodo = "DELETE"; alvo = i; }
    else if (i >= 0)     { metodo = "DELETE"; alvo = d; }
    else if (d >= 0)     { metodo = "PATCH";  alvo = d; }
    else                 { metodo = "POST";   alvo = -1; if (!podeCriar) continue; }
    consulta[0] = 0;
    if (alvo >= 0) {                              // the exact address the account has, never quoted (see the toggles)
      nuvem_url_escapar(urlInteira(addonsRem[alvo].url), escapada, SY_URL_LEITURA * 3);
      snprintf(consulta, SY_URL_LEITURA * 3 + 400, "user_id=eq.%s&profile_id=eq.%d&url=eq.%s",
               dono, addonsPerfilCiclo, escapada);
    }
    jsw_iniciar(&w); jsw_obj_ini(&w);
    if (alvo < 0) {
      jsw_cs(&w, "user_id", perfis_dono());
      jsw_ci(&w, "profile_id", addonsPerfilCiclo);
      jsw_ci(&w, "sort_order", ++ordem);
      jsw_cb(&w, "enabled", 1);
    }
    jsw_cs(&w, "name", ed[e].a.nome);
    jsw_cs(&w, "url", urlInteira(ed[e].a.url));
    jsw_obj_fim(&w);
    r = nuvem_addon_linha(metodo, consulta, strcmp(metodo, "DELETE") ? jsw_texto_final(&w) : NULL,
                          tokenDoCiclo, 8000, &st);
    // Never the address: an addon URL may carry a debrid key.
    // A 200 with [] touched no row: it is not a write, and the edit stays in the journal.
    int tocou = ok2xx(r, st) && js_raiz_array(r) && strchr(js_raiz_array(r), '{');
    printf("[sync] addons: %s de '%s' -> HTTP %d%s\n", metodo, ed[e].a.nome, st,
           tocou ? "" : " (not written)");
    if (tocou) escreveu = 1;
    // Refused for good (not a token, a timeout or a busy server): keeping it would hide what the account really holds.
    else if (st >= 400 && st < 500 && st != 401 && st != 408 && st != 429) { recusada[e] = 1; recusadas++; }
    free(r); jsw_livre(&w);
  }
  if (recusadas) {
    AddonEdicao *atual = calloc(SY_ED_MAX, sizeof *atual);
    pthread_mutex_lock(&addonsToggleTrava);
    if (atual && perfilDoCicloAtual()) {           // read again: the person may have edited meanwhile
      int na = edicoesLer(addonsPerfilCiclo, usuarioDoCiclo, atual), m = 0;
      for (int a = 0; a < na; a++) {
        int fora = 0;
        for (int e = 0; e < k && !fora; e++)
          fora = recusada[e] && atual[a].a.ativo == ed[e].a.ativo && !strcmp(atual[a].a.url, ed[e].a.url) &&
                 !strcmp(atual[a].de, ed[e].de);
        if (!fora) { if (m != a) atual[m] = atual[a]; m++; }
      }
      if (m < na) edicoesGravar(addonsPerfilCiclo, usuarioDoCiclo, atual, m, copiaGeracaoDoCiclo);
    }
    pthread_mutex_unlock(&addonsToggleTrava);
    free(atual);
  }
  free(ed); free(escapada); free(consulta);
  return escreveu;
}

static int addonsAplicar(void) {
  static AddonRemoto local[SY_ADD_MAX];
  int n = addons_exportar(local, SY_ADD_MAX), mudou = 0, i;
  char *anterior;
  const char *txt;
  Jsw w;
  // An empty account list does not replace the local one (addons_definir_lista refuses it) nor becomes a snapshot:
  // writing "[]" would erase the last good list from startup.
  if (!nAddonsRem) return 0;
  // Casa (2026-12-12): what was edited here and the account does not show yet stays on top of it.
  { static AddonEdicao ed[SY_ED_MAX];
    pthread_mutex_lock(&addonsToggleTrava);
    int ne = edicoesLer(addonsPerfilCiclo, usuarioDoCiclo, ed);
    pthread_mutex_unlock(&addonsToggleTrava);
    nAddonsRem = edicoesAplicar(ed, ne, addonsRem, nAddonsRem);
    if (!nAddonsRem) return 0; }
  // Flag per remote addon, first match wins: unacknowledged toggle of this
  // profile; local flag when the list in memory is this profile's (or the
  // package list before any account list); else the remote value. Other
  // clients write default/unsupported enabled values, so existing addon flags
  // belong to this app; only membership/order come from the pull.
  static AddonRemoto pend[SY_ADD_MAX];
  static char buf[SY_URL_LEITURA];
  pthread_mutex_lock(&addonsToggleTrava);
  char *c = contacache_ler(CC_ADDONS_TOGGLES, perfilDoCiclo, usuarioDoCiclo, NULL);
  pthread_mutex_unlock(&addonsToggleTrava);
  int np = c ? lerAddonsPara(c, pend, buf) : 0;
  free(c);
  int donoLista = addons_perfil_da_lista();
  int preservarFlags = !donoLista || donoLista == perfis_ativo();
  for (i = 0; i < nAddonsRem; i++) {
    int j = addonsAchar(pend, np, addonsRem[i].url);
    if (j >= 0) addonsRem[i].ativo = pend[j].ativo;
    else if (preservarFlags && (j = addonsAchar(local, n, addonsRem[i].url)) >= 0)
      addonsRem[i].ativo = local[j].ativo;
  }
  if (!addonsListaIgual(local, n, addonsRem, nAddonsRem))
    mudou = addons_definir_lista(addonsRem, nAddonsRem);
  jsw_iniciar(&w); jsw_arr_ini(&w);
  for (i = 0; i < nAddonsRem; i++) {
    const char *longa = nv_longa_bruto(addonsRem[i].url);
    jsw_obj_ini(&w);
    jsw_cs(&w, "url", longa ? longa : addonsRem[i].url);
    jsw_cs(&w, "name", addonsRem[i].nome);
    jsw_cb(&w, "enabled", addonsRem[i].ativo);
    jsw_obj_fim(&w);
  }
  jsw_arr_fim(&w);
  txt = jsw_texto_final(&w);
  anterior = contacache_ler(CC_ADDONS_APLICADOS, addonsPerfilCiclo, usuarioDoCiclo, NULL);
  if (txt && (!anterior || strcmp(anterior, txt)))
    contacache_gravar_geracao(CC_ADDONS_APLICADOS, addonsPerfilCiclo, usuarioDoCiclo,
                              txt, copiaGeracaoDoCiclo);
  free(anterior); jsw_livre(&w);
  return mudou;
}
static char addonsRestauradosUsuario[80];
static int addonsRestauradosPerfil;
static void addonsRestaurar(void) {
  int perfil = perfis_ativo_addons();
  char *c;
  if (addonsRestauradosPerfil == perfil && !strcmp(addonsRestauradosUsuario, sessao_usuario())) return;
  c = contacache_ler(CC_ADDONS_APLICADOS, perfil, sessao_usuario(), NULL);
  if (c) {
    static AddonRemoto local[SY_ADD_MAX], guardados[SY_ADD_MAX];
    static char url[SY_URL_LEITURA]; // drawing-thread cache restoration
    int n = addons_exportar(local, SY_ADD_MAX), k = lerAddonsPara(c, guardados, url);
    if (!addonsListaIgual(local, n, guardados, k)) addons_definir_lista(guardados, k);
    addons_marcar_da_conta(perfis_ativo());
    free(c);
  }
  snprintf(addonsRestauradosUsuario, sizeof addonsRestauradosUsuario, "%s", sessao_usuario());
  addonsRestauradosPerfil = perfil;
}

// 1 = the account answered; 0 = it failed and there is no point repeating (4xx, table missing); -1 = the SERVER failed
// (no response, 429, 5xx): the whole cycle starts using the local copies (see rodar).
static int puxarAddons(void) {
  char consulta[400], dono[80];
  char *r;
  int st = 0, k, perfilAddons = addonsPerfilCiclo;

  if (!perfis_dono()[0]) return 0;
  nuvem_url_escapar(perfis_dono(), dono, sizeof dono);
  // MEASURED: `sync_pull_addons` DOES NOT EXIST on this server (PGRST202), and the `tv_addons` table does not either.
  // The only path that answers is the `addons` table, which is exactly the happy path of the web app.
  // perfis_ativo_addons(), not perfis_ativo(): a profile marked with uses_primary_plugins READS the addons of profile 1.
  // Asking by its own index returned empty and the profile opened with no addon at all.
  snprintf(consulta, sizeof consulta,
           "user_id=eq.%s&profile_id=eq.%d&select=*&order=sort_order.asc",
           dono, perfilAddons);
  // With the anonymous key, RLS answers 401 "permission denied for table addons": reading someone's rows requires the
  // token of whoever is asking.
  r = tabelaDoCiclo("addons", consulta, &st);
  // The request belongs to the profile/account from before the network. A switch during the response must not store
  // or apply the old list in the new profile.
  if (!perfilDoCicloAtual() || perfilAddons != perfis_ativo_addons()) {
    free(r);
    return 0;
  }
  if (!ok2xx(r, st)) {
    int ausente = r && nuvem_erro_ausente(r);
    if (ausente) printf("[sync] tabela addons ausente\n");
    else if (st) printf("[sync] leitura de addons: HTTP %d\n", st);
    free(r);
    if (ausente || !contacache_falha_transitoria(st)) return 0;
    // THE COPY OF THE LAST GOOD RESPONSE (#215). Without it, a server that is down left the app with no addon at all, and
    // without addons there is no catalog: the home opened empty on every TV at the same time.
    falhaServidor(st);
    { long q = 0;
      char *c = contacache_ler(CC_ADDONS, perfilAddons, usuarioDoCiclo, &q);
      k = c ? lerAddons(c) : 0;
      free(c);
      if (k > 0) {
        nAddonsRem = k;
        temAddonsRem = 1;
        copiaCiclo++;
        copiaQuandoCiclo = q;
        avisoCopia(CC_ADDONS, st, q);
        addonsCiclo = 1;
      } else if (k <= 0) { avisoSemCopia(CC_ADDONS, st); addonsCiclo = 2; }
    }
    return -1;
  }
  k = lerAddons(r);
  // Casa (2026-12-12): the edits made on this TV go up now that the rows are known, and the account is
  // read again so that what is applied is what it really holds. Two rounds also cover an address the
  // account has twice (a DELETE takes the spelling it matched).
  for (int volta = 0; volta < 2; volta++) {
    char *r2;
    int st2 = 0;
    nAddonsRem = k;
    if (!edicoesEnviar(r, volta == 0)) break;
    r2 = tabelaDoCiclo("addons", consulta, &st2);
    if (!perfilDoCicloAtual() || perfilAddons != perfis_ativo_addons()) { free(r2); free(r); return 0; }
    if (!ok2xx(r2, st2)) { free(r2); break; }     // the first reading plus the journal still holds
    free(r); r = r2;
    k = lerAddons(r);
  }
  // Only a NON-EMPTY list becomes a copy: a 200 with an empty array because of a wrong profile (the Mane155 case, below)
  // must not erase the good copy.
  if (k > 0) contacache_gravar_geracao(CC_ADDONS, perfilAddons, usuarioDoCiclo,
                                      r, copiaGeracaoDoCiclo);
  free(r);
  nAddonsRem = k;
  // The main thread may merge/consume addonsRem as soon as it is published.
  // PATCHes use a worker-owned snapshot and never mutate that mailbox.
  nAddonsTogglesRem = k;
  memcpy(addonsTogglesRem, addonsRem, (size_t)k * sizeof *addonsTogglesRem);
  temAddonsRem = 1;
  PRONTO_PUBLICAR(addonsCedo, 1);
  // IT RECORDS THE PROFILE REQUESTED, not only the result. The defect that led to this line (secondary profile with
  // "0 addons", report from Mane155) was a WELL-FORMED request for the wrong profile: PostgREST answers 200 with an
  // empty array, with no error at all, and there was not a single clue in the log about which profile_id had been
  // queried. `perfil != ativo` with `0 linha(s)` is the exact signature of that class of error.
  printf("[sync] addons: perfil %d (ativo %d) -> %d linha(s)\n",
         perfis_ativo_addons(), perfis_ativo(), k);
  return 1;
}

// ---------------------------------------------------------------- plugins
// Nuvio plugin repositories (F09): `plugins` table, the same path as the web (select by user_id/profile_id, order by
// sort_order) and the same profile as the addons (uses_primary_plugins reads that of profile 1). ACK by revision: see
// plugins.h. A local pending change goes up first (including an EMPTY list, when the person removed the last repository)
// and is only confirmed with 2xx; a failed push keeps the pending change and does not let the read overwrite it.
static void sincronizarPlugins(void) {
  static PlugRetrato s;            // sync thread is unique; 24 KB off the stack
  static PlugRepo l[PLUG_REPOS_MAX];
  char consulta[400], dono[80];
  char *r;
  int st = 0, k, perfil = addonsPerfilCiclo;
  if (!perfis_dono()[0]) return;
  plugins_retrato(&s);
  if (s.pendente) {
    Jsw w;
    int i;
    jsw_iniciar(&w);
    jsw_obj_ini(&w);
    jsw_ci(&w, "p_profile_id", perfil);
    jsw_chave(&w, "p_plugins");
    jsw_arr_ini(&w);
    for (i = 0; i < s.n; i++) {
      jsw_obj_ini(&w);
      jsw_cs(&w, "url", s.lista[i].url);
      jsw_cs(&w, "name", s.lista[i].nome);
      jsw_cb(&w, "enabled", s.lista[i].ativo);
      jsw_ci(&w, "sort_order", i);
      // The type that came from the account goes back unchanged: the Android DEX repository does not run here,
      // but it must not disappear from the account because of that.
      jsw_cs(&w, "repo_type", s.lista[i].tipo[0] ? s.lista[i].tipo : "NUVIO_JS");
      jsw_obj_fim(&w);
    }
    jsw_arr_fim(&w);
    jsw_obj_fim(&w);
    r = rpcDoCiclo("sync_push_plugins", jsw_texto_final(&w), &st);
    jsw_livre(&w);
    if (ok2xx(r, st) && perfilDoCicloAtual()) {
      int ok = plugins_confirmar(s.rev, s.geracao);
      printf("[sync] plugins: %d repositorio(s) enviados%s\n", s.n,
             ok ? "" : " (edicao nova ou perfil trocado: pendencia mantida)");
    } else {
      printf("[sync] push de plugins falhou (HTTP %d): edicao local mantida\n", st);
      free(r);
      return;
    }
    free(r);
    plugins_retrato(&s);
    if (s.pendente) return;        // editou de novo durante o push: proximo ciclo
  }
  nuvem_url_escapar(perfis_dono(), dono, sizeof dono);
  snprintf(consulta, sizeof consulta,
           "user_id=eq.%s&profile_id=eq.%d&select=*&order=sort_order.asc", dono, perfil);
  r = tabelaDoCiclo("plugins", consulta, &st);
  if (!ok2xx(r, st) || !perfilDoCicloAtual() || perfil != perfis_ativo_addons()) {
    if (r && nuvem_erro_ausente(r)) printf("[sync] tabela plugins ausente\n");
    else if (st && !ok2xx(r, st)) printf("[sync] leitura de plugins: HTTP %d\n", st);
    free(r);
    return;
  }
  k = plugins_ler_conta(r, l, PLUG_REPOS_MAX);
  free(r);
  if (k < 0) { printf("[sync] plugins: resposta nao e lista, ignorada\n"); return; }
  printf("[sync] plugins: perfil %d -> %d repositorio(s)\n", perfil, k);
  plugins_definir_da_conta(l, k, s.geracao);
}

// ---------------------------------------------------------------- credenciais

static void puxarCredenciais(void) {
  Jsw w;
  char *r;
  int st = 0;
  const char *p;

  jsw_iniciar(&w);
  jsw_obj_ini(&w);
  jsw_ci(&w, "p_profile_id", perfilDoCiclo);
  jsw_obj_fim(&w);
  r = rpcDoCiclo("sync_pull_provider_credentials", jsw_texto_final(&w), &st);
  jsw_livre(&w);
  if (!ok2xx(r, st) || !perfilDoCicloAtual()) { free(r); return; }
  debrid_conta_iniciar(&debridDoCiclo);
  temDebridRem = 1;

  // Trakt, debrid and mdblist share the SAME RPC, separated only by the `provider` field. One read serves all three.
  for (p = js_raiz_array(r); p; p = js_prox(js_fim(p))) {
    const char *f = js_fim(p);
    char prov[48], cred[900];
    if (!js_texto(p, f, "provider", prov, sizeof prov)) continue;
    if (!js_bruto(p, f, "credential_json", cred, sizeof cred)) continue;
    if (!strcmp(prov, "trakt")) {
      // credential_json may come as an OBJECT or as a JSON string: the web handles both. Here it is enough to look for the
      // key inside the raw text.
      char tk[300];
      if (js_texto(cred, cred + strlen(cred), "access_token", tk, sizeof tk)) {
        snprintf(traktTok, sizeof traktTok, "%s", tk);
        temTraktRem = 1;
      }
    }
    else if (!strcmp(prov, "tmdb")) {
      if (js_texto(cred, cred + strlen(cred), "api_key", tmdbKey, sizeof tmdbKey))
        temTmdb = 1;
    }
    else if (!strcmp(prov, "mdblist")) {
      if (js_texto(cred, cred + strlen(cred), "api_key", mdbKey, sizeof mdbKey))
        temMdb = 1;
    }
    else if (!strncmp(prov, "debrid:", 7)) {
      // The loose key serves to resolve a torrent without a url (debrid.c). Whoever has the key embedded in the addon URL is
      // not affected: those already come with a url.
      char k[200];
      if (js_texto(cred, cred + strlen(cred), "api_key", k, sizeof k))
        debrid_conta_definir(&debridDoCiclo, prov + 7, k);
    }
  }
  free(r);
}

// ---------------------------------------------------------------- progress
//
// Lives in syncprog.c (pull/push/apply) on top of progresso.c (the local record). It left here for two reasons: to have
// tests without bringing up the whole cycle, and because the format this file sent diverged from the web in three points
// (key, series type, time): PLANO-PROGRESSO.md, Part 1.

// ---------------------------------------------------------------- so leitura

// THESE SURFACES WERE COUNTED AND THROWN AWAY, and that was the reported defect.
//
// What was written here before, "the native app has no screen of its own for them", was true for SAVED items and for
// WATCHED items when this file was born, and stopped being true: the Library screen exists (src/biblioteca.c) and the
// "watched" history exists (cat_historico_definir_id). The code did not keep up. The effect measured by the reporter
// (@Haylefal, webOS 4) was an empty Library with the "LOCAL" badge on an account that had items: the response arrived,
// became a number in the settings summary and the body was released.
//
// The other side of the rule still holds: the app PULLS and does NOT PUSH any of these. Pushing a list this app does not
// edit would send an empty list, and an empty list erases the data on the person's other devices (section 1.6, rule 2).
//
// An RPC the server does NOT have is NOT asked for again: one trip per cycle, forever, against an error that never changes.
#define SY_AUSENTES 8
static const char *ausentes[SY_AUSENTES];
static int nAusentes;

static int jaAusente(const char *funcao) {
  int i;
  for (i = 0; i < nAusentes; i++)
    if (!strcmp(ausentes[i], funcao)) return 1;
  return 0;
}

// Pulls an array RPC, COUNTS the rows and KEEPS the body in *destino, for the main thread to interpret. Returns the count,
// or -1 when there was no useful response (and then *destino stays as it was).
//
// It replaced a `contarRpc` that only returned the number. The collections already showed why it was not enough: to keep
// the body they called the SAME RPC TWICE per cycle, one to count and one to keep. The cycle had eight requests and one
// of them was an exact copy of the previous one.
//
// The body is NOT interpreted here. This is the network thread; touching the catalog, the collections or the rows from
// here means touching a vector the drawing is reading at that very moment, the same reason why the addons wait for
// sync_passo.
static int puxarBlob(const char *funcao, const char *corpo, char **destino) {
  char *r;
  int st = 0, k = 0;
  const char *p;
  ultimoSt = -2;
  if (jaAusente(funcao)) return -1;
  r = rpcDoCiclo(funcao, corpo, &st);
  ultimoSt = st;
  if (!ok2xx(r, st)) {
    if (r && nuvem_erro_ausente(r)) {
      ultimoSt = -2;
      printf("[sync] %s nao existe neste servidor\n", funcao);
      if (nAusentes < SY_AUSENTES) ausentes[nAusentes++] = funcao;
    } else if (st) {
      printf("[sync] %s: HTTP %d\n", funcao, st);
    }
    free(r);
    return -1;
  }
  for (p = js_raiz_array(r); p; p = js_prox(js_fim(p))) k++;
  if (destino) { free(*destino); *destino = r; }
  else free(r);
  return k;
}

// Glues the JSON array `pagina` onto the end of the `*acum` array (the two `[...]`, as every Supabase RPC responds).
// Returns 1 if it glued. Does not validate the JSON: the reader is contalib, with js.c, which already tolerates whatever comes.
static int colarArray(char **acum, const char *pagina) {
  const char *a, *b, *fa;
  size_t na, nb;
  char *novo;
  if (!*acum) return 0;
  a = strchr(pagina, '[');
  b = strrchr(pagina, ']');
  if (!a || !b || b <= a) return 0;
  a++;
  while (a < b && (unsigned char)*a <= ' ') a++;
  if (a >= b) return 1;                      // pagina vazia: nada a colar
  fa = strrchr(*acum, ']');
  if (!fa) return 0;
  na = (size_t)(fa - *acum);
  nb = (size_t)(b - a);
  novo = (char *)malloc(na + nb + 3);
  if (!novo) return 0;
  memcpy(novo, *acum, na);
  // An accumulated empty array ("[]") does not get a comma before the first item.
  { size_t z = na;
    while (z > 0 && (unsigned char)novo[z - 1] <= ' ') z--;
    na = z;
    if (na > 0 && novo[na - 1] != '[') novo[na++] = ','; }
  memcpy(novo + na, a, nb);
  novo[na + nb] = ']';
  novo[na + nb + 1] = 0;
  free(*acum);
  *acum = novo;
  return 1;
}

// The whole `sync_pull_library`, in pages of CONTALIB_PAGINA, until one comes back incomplete or CONTALIB_PAGINAS pages.
// Returns the total of rows (-1 when any page fails). An incomplete snapshot must never replace membership.
static int puxarBiblioteca(int perfil, char **destino) {
  char corpo[160];
  char *acum = NULL, *pag = NULL;
  int pagina, total = 0, c;
  for (pagina = 0; pagina < CONTALIB_PAGINAS; pagina++) {
    snprintf(corpo, sizeof corpo,
             "{\"p_profile_id\":%d,\"p_limit\":%d,\"p_offset\":%d}",
             perfil, CONTALIB_PAGINA, pagina * CONTALIB_PAGINA);
    c = puxarBlob("sync_pull_library", corpo, pagina ? &pag : &acum);
    if (c < 0) {
      printf("[sync] biblioteca: pagina %d failed; partial snapshot discarded\n", pagina + 1);
      free(acum); free(pag);
      return -1;
    }
    if (pagina && pag) {
      if (!colarArray(&acum, pag)) {
        printf("[sync] biblioteca: page %d assembly failed; partial snapshot discarded\n", pagina + 1);
        free(acum); free(pag);
        return -1;
      }
      free(pag); pag = NULL;
    }
    total += c;
    if (c < CONTALIB_PAGINA) break;
    if (pagina + 1 == CONTALIB_PAGINAS) {
      printf("[sync] biblioteca: page cap reached; partial snapshot discarded\n");
      free(acum);
      return -1;
    }
  }
  free(pag);
  if (destino) { free(*destino); *destino = acum; }
  else free(acum);
  return total;
}

// THE ACCOUNT'S WATCHED ITEMS, all pages (up to CONTALIB_VISTO_PAGINAS), glued into one single array: the same path as
// puxarBiblioteca. A page from the second onward that fails does not bring down the first: what came stays, and the log says so.
static int puxarVistos(int perfil, char **destino) {
  char corpo[160];
  char *acum = NULL, *pag = NULL;
  int pagina, total = 0, c;
  for (pagina = 1; pagina <= CONTALIB_VISTO_PAGINAS; pagina++) {
    snprintf(corpo, sizeof corpo,
             "{\"p_profile_id\":%d,\"p_page\":%d,\"p_page_size\":%d}",
             perfil, pagina, CONTALIB_VISTO_PAGINA);
    c = puxarBlob("sync_pull_watched_items", corpo, pagina > 1 ? &pag : &acum);
    if (c < 0) {
      if (pagina == 1) return -1;
      printf("[sync] vistos: pagina %d falhou; ficando com %d linhas\n", pagina, total);
      break;
    }
    if (pagina > 1 && pag) {
      if (!colarArray(&acum, pag)) {
        printf("[sync] vistos: pagina %d nao colou; ficando com %d linhas\n", pagina, total);
        free(pag); pag = NULL;
        break;
      }
      free(pag); pag = NULL;
    }
    total += c;
    if (c < CONTALIB_VISTO_PAGINA) break;
    if (pagina == CONTALIB_VISTO_PAGINAS)
      printf("[sync] vistos: %d linhas baixadas e a conta tem mais; o resto nao "
             "foi pedido\n", total);
  }
  free(pag);
  if (destino) { free(*destino); *destino = acum; }
  else free(acum);
  return total;
}

// The local copy of a read-only surface, in place of the response the server did not give (#215). Same contract as
// puxarBlob: returns the count (and the body in *destino) or -1 with no copy.
static int copiaBlob(const char *sup, int perfil, int st, char **destino) {
  long q = 0;
  char *c;
  const char *p;
  int k = 0;
  if (!perfilDoCicloAtual()) return -1;
  c = contacache_ler(sup, perfil, usuarioDoCiclo, &q);
  if (!c) { avisoSemCopia(sup, st); return -1; }
  for (p = js_raiz_array(c); p; p = js_prox(js_fim(p))) k++;
  free(*destino);
  *destino = c;
  copiaCiclo++;
  if (!copiaQuandoCiclo) copiaQuandoCiclo = q;
  avisoCopia(sup, st, q);
  return k;
}

// After pulling a surface: a good response becomes the copy; a server failure is replaced by the copy. `n` is what
// puxarBlob/puxarBiblioteca/puxarVistos returned; the return is what stays valid.
static int guardarOuCopia(const char *sup, int perfil, int n, char **blob) {
  if (!perfilDoCicloAtual()) return -1;
  if (n < 0) { free(*blob); *blob = NULL; }
  // A later page may fail after n rows have arrived. That partial list does not replace the last good copy, and it does
  // not hide the server outage.
  if (contacache_falha_transitoria(ultimoSt)) {
    int st = ultimoSt;
    int copia;
    falhaServidor(st);
    copia = copiaBlob(sup, perfil, st, blob);
    if (copia < 0) {
      // Without a complete snapshot, it keeps the surface already in memory. Publishing only the first page would make the
      // other titles disappear.
      free(*blob);
      *blob = NULL;
    }
    return copia;
  }
  // Collections can be a collections_json object rather than a root array.
  // Preserve that successful response for offline use, including count zero.
  if ((n > 0 || (n == 0 && !strcmp(sup, CC_COLECOES))) &&
      *blob && ultimoSt >= 200 && ultimoSt < 300 &&
      (strcmp(sup, CC_COLECOES) || col_resposta_valida(*blob)))
    contacache_gravar_geracao(sup, perfil, usuarioDoCiclo, *blob,
                              copiaGeracaoDoCiclo);
  return n;
}

// The settings blob is NOT counted, it is read: it is the person's layout. Until now this RPC only fed a number into the
// summary, and the ~40 preferences came from the defaults transcribed by hand from the profile of whoever built the package.
static int puxarAjustesPerfil(const char *corpo) {
  char *r;
  int st = 0, ok = 0;
  const char *p;
  carregarProtecaoAjustes();
  // ALWAYS PULLS, even with local protection on: this is the change in this version. The blob is the BASE of the upload merge:
  // without it, empurrarAjustes has nothing to rewrite and would stay silent forever, precisely on the TV that just protected
  // the local settings. What protection now decides is only whether the blob is APPLIED (temAjustesBlob below), not whether it
  // is fetched.
  r = rpcDoCiclo("sync_pull_profile_settings_blob", corpo, &st);
  if (!ok2xx(r, st) || !perfilDoCicloAtual()) { free(r); return 0; }
  // A resposta e [{ "settings_json": { ... } }]; o que interessa e o objeto de
  // dentro, cru e INTEIRO.
  p = js_raiz_array(r);
  if (p) {
    const char *fimObj = js_fim(p);
    const char *k = strstr(p, "\"settings_json\"");
    if (k && k < fimObj) {
      const char *v = strchr(k, ':');
      if (v) {
        v++;
        while (*v && (unsigned char)*v <= ' ') v++;
        if (*v == '{') {
          const char *f = js_fim(v);
          size_t n = (size_t)(f - v);
          char *novo = (char *)malloc(n + 1);
          if (novo) {
            memcpy(novo, v, n);
            novo[n] = 0;
            if (nv_perfil_sessao_travar(sessaoDoCiclo)) {
              free(ajustesBlob);
              ajustesBlob = novo;
              ajustesBlobGeracao++;
              ajustesBlobPerfil = perfilDoCiclo;
              temAjustesBlob = aplicarAjustes;
              ok = 1;
              nv_perfil_sessao_destravar();
              printf("[sync] blob de ajustes: %d bytes\n", (int)n);
            } else free(novo);
          }
        } else {
          // The web also accepts the blob as a serialized JSON STRING. This server returns an object; if it ever returns a string, the
          // right thing is to say so and not apply a fragment.
          printf("[sync] blob de ajustes nao veio como objeto; nao aplicado\n");
        }
      }
    }
  }
  // A successful empty result is a new account, not a failed pull. It is
  // safe to seed an empty base only after the server confirmed its absence.
  const char *empty = r;
  char raw[16];
  while (*empty && (unsigned char)*empty <= ' ') empty++;
  int noSettings = *empty == '[';
  if (noSettings) {
    empty++; while (*empty && (unsigned char)*empty <= ' ') empty++;
    noSettings = *empty == ']';
  }
  if (!ok && (noSettings || (js_bruto(r, NULL, "settings_json", raw, sizeof raw) && !strcmp(raw, "null")))) {
    if (nv_perfil_sessao_travar(sessaoDoCiclo)) {
      free(ajustesBlob);
      ajustesBlob = strdup("{}");
      ajustesBlobPerfil = perfilDoCiclo;
      ajustesBlobGeracao++;
      temAjustesBlob = aplicarAjustes;
      ok = ajustesBlob != NULL;
      nv_perfil_sessao_destravar();
    }
  }
  free(r);
  return ok;
}

// THIS TV'S SETTINGS -> ACCOUNT (#85). Pushes the MERGED blob: what came from the account, with the local values written over
// the keys this app knows. See ajustes_mesclar_blob for the rule on what goes up.
//
// THREE LOCKS, all against the same family of defect: the device erasing account data.
//   1. NO BASE, NO PUSH. If no pull of this profile brought a blob (network down, first startup, profile without saved settings),
//      there is nothing to merge and nothing is sent. Building a blob from scratch here would send this app's ~40 keys and erase
//      all the others from the account: the "empty list erases everything" of section 1.6, in the settings version.
//   2. AFTER THE PULL OF THIS SAME CYCLE. The base is always the newest one the server gave, so what only the web changed is not
//      overwritten by an old blob kept in memory.
//   3. Existing web keys keep their types; portable C preferences use c_settings_v1, including accounts with a confirmed empty blob.
//
// The stored base is replaced by what was ACCEPTED: without this, the next cycle would merge over a blob the server no longer
// has and would send the same difference again.
static void empurrarAjustes(void) {
  char *mesclado = NULL, *r;
  Jsw w;
  int st = 0;
  if (!sujoAjustes || !temAjustesPerfil || temAjustesBlob ||
      __atomic_load_n(&ajustesRestaurando, __ATOMIC_ACQUIRE)) return;
  if (ajustes_edicao_perfil()) return;
  if (jaAusente("sync_push_profile_settings_blob")) return;
  if (!nv_perfil_sessao_travar(sessaoDoCiclo)) return;
  if (!ajustesBlob) {
    nv_perfil_sessao_destravar();
    printf("[sync] ajustes locais pendentes, mas sem blob da conta para costurar: nada enviado\n");
    return;
  }
  if (ajustes_mesclar_blob(ajustesBlob, &mesclado) <= 0 || !mesclado) {
    // Nothing differs from the freshly pulled account blob: skip the upload.
    free(mesclado);
    sujoAjustes = 0;
    nv_perfil_sessao_destravar();
    return;
  }
  nv_perfil_sessao_destravar();
  jsw_iniciar(&w);
  jsw_obj_ini(&w);
  jsw_ci(&w, "p_profile_id", perfilDoCiclo);
  jsw_cs(&w, "p_platform", "tv");
  jsw_chave(&w, "p_settings_json");
  jsw_bruto(&w, mesclado);
  jsw_obj_fim(&w);
  r = rpcDoCiclo("sync_push_profile_settings_blob", jsw_texto_final(&w), &st);
  jsw_livre(&w);
  if (!nv_perfil_sessao_travar(sessaoDoCiclo)) { free(r); free(mesclado); return; }
  if (ok2xx(r, st)) {
    sujoAjustes = 0;
    free(ajustesBlob);
    ajustesBlob = mesclado;
    ajustesBlobGeracao++;
    // Does NOT turn on temAjustesBlob: the blob is now the local state; applying it would be work to change nothing.
    printf("[sync] ajustes desta TV guardados na conta\n");
  } else {
    free(mesclado);
    if (r && nuvem_erro_ausente(r)) {
      // THE SERVER DOES NOT HAVE THE FUNCTION. This is the case that keeps `ajustes-locais.txt` existing: without a push, the only defense
      // against the next startup undoing the local change is still not applying the blob.
      printf("[sync] sync_push_profile_settings_blob nao existe neste servidor: "
             "ajustes ficam locais (ajustes-locais.txt)\n");
      if (nAusentes < SY_AUSENTES)
        ausentes[nAusentes++] = "sync_push_profile_settings_blob";
    } else {
      // `sujoAjustes` STAYS ON: 5xx and network down are to be retried on the next cycle. A 4xx stays too: it is cheap, and the cycle is 5 minutes.
      printf("[sync] push de ajustes falhou (HTTP %d)\n", st);
    }
  }
  free(r);
  nv_perfil_sessao_destravar();
}

// The whole response is kept, not interpreted here: whoever reads it is catordem.c, on the main thread. Interpreting it on this
// thread would change the order of the rows in the middle of a frame that is already drawing the home: the same reason the addons
// wait for sync_passo.
static int puxarCatHome(const char *corpo) {
  char *r;
  int st = 0;
  if (jaAusente("sync_pull_home_catalog_settings")) return 0;
  r = rpcDoCiclo("sync_pull_home_catalog_settings", corpo, &st);
  if (!ok2xx(r, st)) {
    // PRINTS, as the contarRpc that used to be here already did. Without this line, a missing RPC and an empty response had the SAME
    // symptom in the log: silence. That is exactly what happened on the first deploy: there was no way to know whether the server
    // lacked the function or the account had not configured any order. One case is a server limitation, the other is the app working;
    // confusing them costs an investigation session.
    printf("[sync] ordem de catalogos: HTTP %d%s\n", st,
           (r && nuvem_erro_ausente(r)) ? " (funcao nao existe neste servidor)" : "");
    if (r && nuvem_erro_ausente(r) && nAusentes < SY_AUSENTES)
      ausentes[nAusentes++] = "sync_pull_home_catalog_settings";
    // The order already has its own copy (catordemcache.c), restored in sync_iniciar before any network: here it is enough not to touch it.
    if (!(r && nuvem_erro_ausente(r)) && contacache_falha_transitoria(st)) {
      falhaServidor(st);
      if (catordem_tem_ordem())
        printf("[sync] servidor da conta indisponivel (HTTP %d): fica a ordem de catalogos guardada\n", st);
    }
    free(r);
    return 0;
  }
  free(catHomeBlob);
  catHomeBlob = r;          // o fio principal libera depois de ler
  temCatHomeBlob = 1;
  return 1;
}

static void puxarSoLeitura(void) {
  char corpo[160];
  int perfil = perfis_ativo();

  snprintf(corpo, sizeof corpo, "{\"p_profile_id\":%d}", perfil);
  cColecoes = puxarBlob("sync_pull_collections", corpo, &colBlob);
  cColecoes = guardarOuCopia(CC_COLECOES, perfil, cColecoes, &colBlob);
  // Collections RPC may return an object: a zero array count is still a successful blob.
  if (cColecoes >= 0 && colBlob) temColBlob = 1;

  // THE LIBRARY IS PAGINATED, and the old code did not send the page.
  //
  // READ in the web app (NuvioWeb-0.3.38-beta, js/core/profile/savedLibrarySyncService.js:7): the service it calls "saved library"
  // uses the RPC `sync_pull_library` with { p_profile_id, p_limit, p_offset } and adds pages of 500 until one comes back incomplete.
  //
  // THE DEAD CALL THAT WAS REMOVED FROM HERE: there was a second request to `sync_pull_saved_library`, with these same parameters.
  // That function does not exist, neither on this server (PGRST202, measured and recorded in section 1.4 of PLANO-CONTA-SYNC.md, line 114)
  // nor anywhere else: the web itself, in the file above, calls `sync_pull_library`. The table in section 1.4 lists "Biblioteca" and
  // "Biblioteca salva" as two surfaces; they are the SAME one, and the old code had the two halves swapped: it called `sync_pull_library`
  // without the page parameters and `sync_pull_saved_library` with them.
  //
  // PAGES UNTIL ONE COMES BACK INCOMPLETE, as the web does. It was ONE page of the ceiling size (200), and that hid the newly saved title
  // from anyone with more than that: the server does not promise an order, so the first page is not the newest ones (issue from
  // Owlphibia29, "the counter never went past 205"). The pages are GLUED into one single array and contalib keeps the newest CONTALIB_MAX.
  cBiblio = puxarBiblioteca(perfil, &bibBlob);
  cBiblio = guardarOuCopia(CC_BIBLIOTECA, perfil, cBiblio, &bibBlob);
  if (cBiblio >= 0) temBibBlob = 1;

  // MEASURED: `p_page` starts at 1. With 0 the server answers 400 "OFFSET must not be negative": its count is (p_page - 1) * p_page_size.
  // 900 is the web's page size (WATCHED_ITEMS_PAGE_SIZE), not a number chosen here. All pages, as the web does (puxarVistos, issue #199).
  cVistos = puxarVistos(perfil, &vistosBlob);
  cVistos = guardarOuCopia(CC_VISTOS, perfil, cVistos, &vistosBlob);
  if (cVistos >= 0) temVistosBlob = 1;

  snprintf(corpo, sizeof corpo,
           "{\"p_profile_id\":%d,\"p_platform\":\"tv\"}", perfil);
  temAjustesPerfil = puxarAjustesPerfil(corpo);

  snprintf(corpo, sizeof corpo,
           "{\"p_profile_id\":%d,\"p_platform\":\"home_catalog_shared\"}", perfil);
  temCatHome = puxarCatHome(corpo);
}

// THE ACCOUNT SERVER WENT DOWN IN THE MIDDLE OF THE CYCLE (the addons failed with 5xx/429/no response): the rest of the cycle does NOT
// go to the network. Each RPC would wait for the same 504 (up to 25 s each, ~10 RPCs: minutes of an empty home) and hammer a server
// that is already down. The read-only surfaces come from the copy; nothing goes up: going up requires the base the server did not give.
static void soLeituraDaCopia(int st) {
  int perfil = perfis_ativo();
  cColecoes = copiaBlob(CC_COLECOES, perfil, st, &colBlob);
  // Collections RPC may return an object: a zero array count is still a successful blob.
  if (cColecoes >= 0 && colBlob) temColBlob = 1;
  cBiblio = copiaBlob(CC_BIBLIOTECA, perfil, st, &bibBlob);
  if (cBiblio >= 0) temBibBlob = 1;
  cVistos = copiaBlob(CC_VISTOS, perfil, st, &vistosBlob);
  if (cVistos >= 0) temVistosBlob = 1;
  if (catordem_tem_ordem())
    printf("[sync] ordem de catalogos: fica a guardada neste aparelho\n");
}

// ---------------------------------------------------------------- ciclo

// Start of the cycle on the wall clock: what the account journal confirmed BEFORE this is already reflected in this cycle's pull (contapend_podar).
static long long cicloInicioMs;

typedef struct {
  pthread_t fio;
  int perfil, n;
  NvPerfilSessao sessao;
} ProgressoSync;

static int progressoPuxar(int perfil, NvPerfilSessao sessao) {
  int n = syncprog_puxar_sessao(perfil, sessao);
  if (n >= 0 && nv_perfil_sessao_travar(sessao)) {
    if (perfilDoCicloAtual()) PRONTO_PUBLICAR(progressoCedo, 1);
    nv_perfil_sessao_destravar();
  }
  return n;
}
static void *fioProgresso(void *u) {
  ProgressoSync *p = u;
  p->n = progressoPuxar(p->perfil, p->sessao);
  return NULL;
}

static void *rodar(void *u) {
  int puxouAddons, nProgresso = -1;
  ProgressoSync *progresso = NULL;
  (void)u;
  cicloInicioMs = contapend_agora_ms();
  foraCiclo = 0;
  copiaCiclo = 0;
  addonsCiclo = 0;
  copiaQuandoCiclo = 0;
  addonsLidosCiclo = 0;
  perfis_puxar_sessao(sessaoDoCiclo, usuarioDoCiclo, tokenDoCiclo);
  if (!perfilDoCicloAtual()) {
    estado = SYNC_PRONTO;
    PRONTO_PUBLICAR(fioPronto, 1);
    return NULL;
  }
  // PENDING PROFILE CHOICE: STOP HERE, and do not guess profile 1.
  //
  // Issue #19, "Random Profile Data Appears Briefly Before My Trakt Profile Loads". Everything else in this cycle is PER PROFILE: addons,
  // credentials, progress, library, views, collections, settings, home catalogs; each RPC carries p_profile_id. `ativo` starts at 1 (perfis.c)
  // and only becomes the real profile when someone chooses. In an account with more than one profile and no saved choice on THIS TV, the first
  // cycle pulled everything from profile 1, the home was built with its data, the person chose their profile and everything switched: exactly what
  // the reporter describes and filmed.
  //
  // This WAS KNOWN and was written in app.c, at the point that runs the second cycle: "brings the addons and the progress OF THIS PROFILE, not
  // those of profile 1 that the first cycle picked up for lack of a choice". The second round fixed the data; it did not fix what the person had
  // already seen on screen.
  //
  // An empty home for a few seconds is better than another profile's home. And it costs nothing to whoever has already chosen: with a saved profile,
  // perfis_precisa_escolher() is false and the cycle runs in full, as always. app.c opens the choice screen and calls sync_iniciar() again as soon
  // as there is a choice.
  if (perfis_precisa_escolher()) {
    printf("[sync] ciclo interrompido: %d perfis e nenhum escolhido nesta TV\n",
           perfis_n());
    fflush(stdout);
    resumoFixo("aguardando escolha de perfil");
    cicloInterrompido = 1;
    estado = SYNC_PRONTO;
    PRONTO_PUBLICAR(fioPronto, 1);
    return NULL;
  }
  // The profile pull may have refreshed primary-addon inheritance. Freeze
  // that effective owner only after the same session's profiles are loaded.
  addonsPerfilCiclo = perfis_ativo_addons();
  addonsLidosCiclo = puxouAddons = puxarAddons();
  if (puxouAddons < 0) {
    char d[32];
    if (temAddonsRem) PRONTO_PUBLICAR(addonsCedo, 1);
    soLeituraDaCopia(foraCiclo > 0 ? foraCiclo : 0);
    contacache_data(copiaQuandoCiclo, d, sizeof d);
    { SyncResumo r;
      memset(&r, 0, sizeof r);
      r.http = foraCiclo > 0 ? foraCiclo : 0;
      snprintf(r.data, sizeof r.data, "%s", d);
      r.tipo = copiaCiclo ? RES_FORA_COPIA : RES_FORA_SEM;
      resumoPublicar(&r); }
    estado = SYNC_PRONTO;
    PRONTO_PUBLICAR(fioPronto, 1);
    return NULL;
  }
  // THE ADDONS ARE THE SECOND RPC OF THE CYCLE, AND THEY WERE APPLIED ON ITS LAST LINE.
  //
  // MEASURED ON THE C9, at startup with an account: the account's addons arrive in ~2 s and were applied at t=28 s, because sync_passo only
  // looks at the buffer when `fioPronto` is set, and `fioPronto` is the end of rodar(), after puxarSoLeitura(), which does seven RPCs. The effect
  // was not a delay, it was WORK REDONE: discovery started at t=0.8 s with the LOCAL addons, spent 24 s (14 s of Trakt in series + 7 s of manifests)
  // to publish the home, and then the `remontar` of this cycle threw everything away and rebuilt it with the 7 addons of the account, finishing at
  // t=40 s. Two full laps, and the first was useless: in a distributed package it does not even have a local addon to use.
  //
  // Publishing here, the rebuild happens with ~1.5 s of discarded work instead of 27 s.
  //
  // Resuming is released first, but it is not a barrier for credentials, collections or order. The request has its own profile/session and the box
  // continues to be applied on the main thread under the recency rules of syncprog.
  progresso = calloc(1, sizeof *progresso);
  if (progresso) {
    progresso->perfil = perfilDoCiclo;
    progresso->sessao = sessaoDoCiclo;
    if (pthread_create(&progresso->fio, NULL, fioProgresso, progresso) != 0) {
      free(progresso); progresso = NULL;
    }
  }
  // Sem memoria/fio, a mesma operacao em serie preserva o resultado.
  if (!progresso) nProgresso = progressoPuxar(perfilDoCiclo, sessaoDoCiclo);
  puxarCredenciais();
  puxarSoLeitura();
  // Only these two bodies pass to the main thread. The pushes do not read them; ajustesBlob, credentials and the other boxes keep the final gate.
  PRONTO_PUBLICAR(estruturaCedo, 1);
  // The cycle owner does not leave, nor start a push, before the progress pull finishes. That way no request outlives its data or a new sync.
  if (progresso) {
    pthread_join(progresso->fio, NULL);
    nProgresso = progresso->n;
    free(progresso);
  }
  // Push AFTER pull, like the web's startupSyncService: pulling after pushing would make the device overwrite with what it had just sent itself.
  // The pulled data is NOT applied here, but in sync_passo, on the main thread, and there the rule is "local pending wins": what was watched between
  // the pull and the push does not roll back.
  // THE PERSON OPENED ANOTHER SESSION IN THE MIDDLE OF THE CYCLE: nothing else goes up. The profile and the JWT were captured at dispatch; the
  // merge base also belongs to that cycle. sync_passo discards the result and asks for the current round again, including when the person returns
  // to the same profile.
  if (!perfilDoCicloAtual()) {
    printf("[sync] perfil trocado no meio do ciclo (%d -> %d): nada sobe\n",
           perfilDoCiclo, perfis_ativo());
    fflush(stdout);
    resumoFixo("perfil trocado; sincronizando de novo");
    estado = SYNC_PRONTO;
    PRONTO_PUBLICAR(fioPronto, 1);
    return NULL;
  }
  // AFTER puxarSoLeitura, for the same reason as the addons and with an aggravating factor: the merge base is the blob that has just arrived. See empurrarAjustes.
  empurrarAjustes();
  sincronizarPlugins();
  // Always, not only when `sujoProgresso`: rows migrated from the old format are born pending without anyone having marked anything.
  // "Send history to the Nuvio account" turned off on this profile: the progress does not go up (the pull continues, the account may have things from another TV).
  if (!ajustes_hist_conta()) sujoProgresso = 0;
  else if (syncprog_empurrar_sessao(perfilDoCiclo, sessaoDoCiclo) >= 0) sujoProgresso = 0;
  // THE ACCOUNT JOURNAL (views and Saved items marked on this TV): AFTER the pull, like the rest. It is the retry for whoever failed offline:
  // each cycle tries again whatever has not yet had a 2xx.
  contapend_enviar();
  contapend_reenviar();
  // Pending addon writes run last, with a two-second budget for the whole batch.
  if (puxouAddons == 1) addonsEnviarToggles(addonsTogglesRem, nAddonsTogglesRem);

  { SyncResumo r;
    memset(&r, 0, sizeof r);
    r.pend = contapend_pendentes();
    r.n[0] = nAddonsRem; r.n[1] = nProgresso < 0 ? 0 : nProgresso;
    r.n[2] = cVistos < 0 ? 0 : cVistos; r.n[3] = cBiblio < 0 ? 0 : cBiblio;
    r.n[4] = cColecoes < 0 ? 0 : cColecoes;
    r.trakt = temTraktRem;
    r.tipo = RES_CICLO;
    resumoPublicar(&r); }
  estado = SYNC_PRONTO;
  PRONTO_PUBLICAR(fioPronto, 1);
  return NULL;
}

// THE LOCAL ORDER DOES NOT DEPEND ON THE NETWORK, AND IT ALSO DOES NOT DEPEND ON THE THREAD (#125).
//
// This used to live AFTER `if (fioVivo) return` in sync_iniciar. Startup with a multi-profile account calls sync_iniciar with the saved profile,
// the thread stops at "cycle interrupted" waiting for the question, and the person answers. If they answer before sync_passo sees the thread finish
// (the question opens from the profile cache on the first frame, and perfis_puxar is still on the network), the sync_iniciar of the choice returned
// on the first line: the cache of the chosen profile was never read, and the home stayed in the order of the saved profile (or the default) until
// the account's blob arrived and reordered everything. MEASURED in tests/syncordem.sh, session 5: saved 1, chooses 2 with the thread alive -> no
// "order restored ... (profile 2)", and then "3 in the account's order" + "order saved": the same pair of lines as the field logs.
//
// Also restore before the brake, as before: on a boot after an update, with no internet or with the server paused, the Home still has to open
// with the choice that was already on the device.
//
// ALSO REBUILDS WHEN THE NEW PROFILE HAS NO CACHE, if there was an order in memory: catordem_cache_carregar forgets the previous order before reading,
// and the home would be drawn in the order of the OTHER profile until the network answered.
static void restaurarOrdemLocal(void) {
  int tinha, mudou;
  if (!sessao_logada() || catordemCachePerfil == perfis_ativo()) return;
  tinha = catordem_tem_ordem();
  mudou = catordem_cache_carregar(perfis_ativo(), sessao_usuario());
  catordemCachePerfil = perfis_ativo();
  if (mudou || tinha) desc_remontar_fileiras();
}

// MANUAL ADDON SYNC (#360). `manualRodando` is only on when the thread carrying the request was created: a click with a cycle already in the air waits
// for it to finish and asks for another, because what was in the air may have read the account BEFORE the click.
static int manualPedido, manualRodando, manualResultado, manualAdd, manualRem, manualMud;
static AddonRemoto manualAntes[SY_ADD_MAX];
static int manualAntesN;

void sync_iniciar(void) {
  plugins_perfil_mudou();   // conta/perfil novos: estado e geracao dos plugins
  colfileiras_contexto();
  cat_historico_contexto(sessao_logada() ? sessao_usuario() : "",
                         sessao_logada() ? perfis_ativo() : 0);
  restaurarOrdemLocal();
  // #360: addon pending changes from the previous version disappear on the first run, with or without login: they would never be read or sent again.
  addonsEsquecer();
  if (!sessao_logada()) return;
  // Cached sources are private to this session and do not touch the worker's
  // staging buffers. Restore them even while an old sync drains or backs off.
  addonsRestaurar();
  desc_sessao_preparada();
  // A REQUEST MADE WITH THE THREAD ALIVE IS NOT LOST. Returning silently left a hole: the thread in the air may be exactly the one interrupted by the
  // profile question, and then the full cycle of the chosen profile only started with sync_periodico, five minutes later (the interrupted cycle marks
  // SYNC_PRONTO and counts as `ultimoOk`). sync_passo decides, when the thread finishes, whether another round is needed.
  if (fioVivo) { pedidoComFioVivo = 1; return; }
  pedidoComFioVivo = 0;
  if (nuvem_freio_ativo()) return;
  ajustesDetectarMudancas();
  addonsPerfilCiclo = perfis_ativo_addons();
  cicloInterrompido = 0;
  perfilDoCiclo = perfis_ativo();
  copiaGeracaoDoCiclo = contacache_geracao();
  sessaoDoCiclo = nv_perfil_sessao_ler();
  if (!sessao_identidade_local_copiar(usuarioDoCiclo, sizeof usuarioDoCiclo,
                                    tokenDoCiclo, sizeof tokenDoCiclo) ||
      !perfilDoCicloAtual()) {
    memset(tokenDoCiclo, 0, sizeof tokenDoCiclo);
    return;
  }
  estado = SYNC_RODANDO;
  __atomic_store_n(&fioPronto, 0, __ATOMIC_RELAXED);
  __atomic_store_n(&progressoCedo, 0, __ATOMIC_RELAXED);
  __atomic_store_n(&estruturaCedo, 0, __ATOMIC_RELAXED);
  progressoAplicadoCedo = 0;
  if (pthread_create(&fio, NULL, rodar, NULL) == 0) { pthread_detach(fio); fioVivo = 1; if (manualPedido) manualRodando = 1; }
  else { estado = SYNC_FALHOU; resumoFixo("sem fio para sincronizar"); }
}

// An automatic cycle, if the interval has already passed. Returns 1 when it fired. Separate from sync_passo because whoever calls knows whether the
// moment is good: during playback it is NOT: a burst of HTTP in the middle of the video competes for CPU and network with the decoder, and a stutter
// in the image costs more than 5 minutes of delay in the progress.
int sync_periodico(unsigned agoraMs) {
  if (!sessao_logada() || fioVivo) return 0;
  if (nuvem_freio_ativo()) return 0;
  // With no successful cycle yet, whoever called sync_iniciar is in charge: there is no point insisting on top of a failure the brake is already holding.
  if (!ultimoOk) return 0;
  // With the account server down, the next round comes first: it is the one that replaces the copy with the real response when it comes back. The brake
  // in nuvem.c (above) still sets the pace of the attempts.
  if (agoraMs - ultimoOk < (foraHttp ? SYNC_RETENTA_MS : SYNC_INTERVALO_MS)) return 0;
  sync_iniciar();
  return 1;
}

// HOW MUCH THE CYCLE COSTS ON THE MAIN THREAD. Logs from the owner's TCL Smart TV Pro (Android 14, Mali-G52, 04/10/2026): every five minutes a frame
// with `upd=59..232 ms`, always in the same second as "[colecoes] 129 pastas vindas da conta". The log showed THAT it was the cycle, not WHICH step.
// The line is printed only when the total passes 8 ms (half a frame), once per cycle.
static double syncRelogioMs(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return t.tv_sec * 1000.0 + t.tv_nsec / 1e6;
}
enum { SP_ADDONS, SP_CRED, SP_ORDEM, SP_COLECOES, SP_SINCRONIZAR, SP_BIBLIOTECA,
       SP_VISTOS, SP_REMONTAR, SP_AJUSTES, SP_PROGRESSO, SP_N };
static double spMs[SP_N], spMarca;
static void spMarcar(int fase) { double t = syncRelogioMs(); spMs[fase] += t - spMarca; spMarca = t; }
static void spRelatar(void) {
  static const char *const NOME[SP_N] = { "addons", "credenciais", "ordem", "colecoes",
    "sincronizar", "biblioteca", "vistos", "remontar", "ajustes", "progresso" };
  double total = 0;
  int i;
  for (i = 0; i < SP_N; i++) total += spMs[i];
  if (total >= 8.0) {
    printf("[sync] aplicado no fio principal em %.1f ms:", total);
    for (i = 0; i < SP_N; i++) if (spMs[i] >= 0.5) printf(" %s=%.1f", NOME[i], spMs[i]);
    printf("\n");
    fflush(stdout);
  }
}

// On the main thread: consumes each body once, before or at the end of the cycle. None of these bodies takes part in a push; the rest keeps fioPronto.
static int aplicarEstruturaDaConta(int medir) {
  int mudou = 0;
  int atualizarColecoes = temColBlob || temCatHomeBlob;
  // One rebuild per sync cycle would cost the whole home every 5 minutes, and this TV's jank baseline has no room for that; two rebuilds in the same frame
  // (addons and order) would cost double for nothing.
  if (temCatHomeBlob && catHomeBlob) {
    if (catordem_ler(catHomeBlob)) {
      catordem_cache_gravar(perfis_ativo(), sessao_usuario(), catHomeBlob);
      if (catordem_tem_ocultar_nao_lancados())
        ajustes_definir_ocultar_nao_lancados(catordem_ocultar_nao_lancados());
      // `hide_catalog_underline` is read and NOT applied: this app draws no catalog underline. Reading it already avoids confusing "the account did not send it"
      // with "the account sent false" when the row gets a label.
      mudou = 1;
    }
    free(catHomeBlob);
    catHomeBlob = NULL;
    temCatHomeBlob = 0;
  }
  if (medir) spMarcar(SP_ORDEM);
  if (temColBlob && colBlob) {
    unsigned antes = col_revisao();
    colfileiras_receber(colBlob);
    if (antes != col_revisao()) mudou = 1;
    free(colBlob); colBlob = NULL; temColBlob = 0;
  }
  if (medir) spMarcar(SP_COLECOES);
  // Publish account additions, removals and visibility while Settings is open;
  // relying on the next Home draw left the editor on an older snapshot (#233).
  if (atualizarColecoes) colfileiras_sincronizar();
  if (medir) spMarcar(SP_SINCRONIZAR);
  return mudou;
}

void sync_passo(unsigned agoraMs) {
  if (sessao_logada()) desc_sessao_passo();
  // Consumes only one response from the account/profile that asked for it. The network stays on the same thread as always; a slow collection does not hold
  // the progress already received.
  if (PRONTO_LER(progressoCedo)) {
    __atomic_store_n(&progressoCedo, 0, __ATOMIC_RELAXED);
    if (perfilDoCicloAtual()) {
      if (syncprog_aplicar(NULL) > 0) {
        progressoAplicadoCedo = 1;
        desc_refazer_continuar();
      }
    } else syncprog_esquecer();
  }
  // BEFORE THE `fioPronto` GATE: see the comment in rodar(). The rest of the cycle is still applied all at once, at the end: addons and progress go out first,
  // for discovery and the return to what was being watched.
  if (PRONTO_LER(addonsCedo)) {
    __atomic_store_n(&addonsCedo, 0, __ATOMIC_RELAXED);
    if (temAddonsRem && perfilDoCicloAtual()) {
      // _addons: a round that has not yet read the list (the case of startup and of the profile choice) serves the request by itself, without being thrown away.
      // The list counts for pruning rows ONLY AFTER being marked as belonging to this profile, and before desc_repetir_addons, so the round it triggers can already
      // prune. See addons_marcar_da_conta.
      { int mudou = addonsAplicar();
        int antes = addons_perfil_da_lista();
        if (nAddonsRem > 0) addons_marcar_da_conta(perfilDoCiclo);
        // #392: an identical list from another profile for this one: redoes the record.
        if (mudou || (nAddonsRem > 0 && antes > 0 && antes != perfilDoCiclo))
          desc_repetir_addons(); }
      temAddonsRem = 0;
    }
  }
  if (PRONTO_LER(estruturaCedo)) {
    __atomic_store_n(&estruturaCedo, 0, __ATOMIC_RELAXED);
    if (nv_perfil_sessao_travar(sessaoDoCiclo)) {
      if (perfilDoCicloAtual()) {
        if (aplicarEstruturaDaConta(0)) desc_remontar_fileiras();
        PRONTO_PUBLICAR(estruturaSessaoAplicada, sessaoDoCiclo);
        PRONTO_PUBLICAR(estruturaPerfilAplicado, perfilDoCiclo);
        PRONTO_PUBLICAR(estruturaAplicada, 1);
      }
      nv_perfil_sessao_destravar();
    }
  }
  // ALSO BEFORE THE GATE, and for a different reason from the addons: discovery republishes the whole catalog several times per cycle (cat_definir_tudo), and each
  // republication erases the items the account added. Without this line the account's Library worked from the end of the sync until the end of discovery, and then
  // emptied itself: an intermittent, silent defect, which is the worst kind this area produces.
  //
  // Cost in the common case: one integer comparison (cat_n) and a 16-byte strcmp. Nothing is redone while the catalog stays the same.
  contalib_reconciliar();
  if (!fioVivo || !PRONTO_LER(fioPronto)) return;
  fioVivo = 0;
  __atomic_store_n(&fioPronto, 0, __ATOMIC_RELAXED);
  memset(spMs, 0, sizeof spMs);
  spMarca = syncRelogioMs();

  // THE WHOLE CYCLE BELONGS TO ONE PROFILE ONLY. Switching profile with the thread in the air (the person enters 1 and goes back to 2 before the cycle ends)
  // used to apply the cycle of 1 to 2: collections, library, views, the Trakt credential and the PROGRESS. prog_aplicar_remoto writes with perfis_ativo(), so the
  // rows of 1 went into the file as if they were from 2, and the "Continue watching" of 2 became that of 1 (measured on the owner's C9, 24/09: 103 rows accepted).
  // Discard everything and request the return of the right profile; what was already on screen belongs to the new profile (invalidarPerfil in app.c).
  if (!contaDoCicloAtual() || !nv_perfil_sessao_atual(sessaoDoCiclo) ||
      (!cicloInterrompido && !perfilDoCicloAtual())) {
    printf("[sync] ciclo do perfil %d descartado: o perfil ativo agora e %d\n",
           perfilDoCiclo, perfis_ativo());
    fflush(stdout);
    temAddonsRem = 0;
    temTraktRem = 0; traktTok[0] = 0;
    temTmdb = temMdb = temDebridRem = 0;
    free(catHomeBlob); catHomeBlob = NULL; temCatHomeBlob = 0;
    free(colBlob);     colBlob = NULL;     temColBlob = 0;
    free(bibBlob);     bibBlob = NULL;     temBibBlob = 0;
    free(vistosBlob);  vistosBlob = NULL;  temVistosBlob = 0;
    temAjustesBlob = 0;
    // The blob that the discarded cycle brought is from the previous profile: it does not stay as the merge base nor as "From the account" of the new profile (#378).
    if (ajustesBlob && ajustesBlobPerfil != perfis_ativo()) {
      free(ajustesBlob);
      ajustesBlob = NULL;
    }
    syncprog_esquecer();
    pedidoComFioVivo = 0;
    sync_iniciar();
    return;
  }

  // A credential that changes the CONTENT of the catalog forces a rebuild. This applies to Trakt (its own rows) and to the addons (they are the source of the catalogs).
  // The TMDB and mdblist keys only enrich what is already there.
  // TWO SIGNALS, not one. `remontar` joined four causes with very different costs: addons and Trakt change WHAT TO FETCH and require a new network cycle; catalog order and
  // collections change ONLY WHICH ROWS EXIST and in what sequence, with no item changing. Triggering desc_repetir() because of the last two redid Trakt and every
  // manifest for nothing, and since the new cycle published a different set from the previous one, the home loaded one catalog, swapped it for another and only then settled
  // into the final order.
  { int remontar = 0, soFileiras = 0, soAddons = 0;
  // ONLY REBUILDS WHEN THE LIST REALLY CHANGED. Turning `remontar` on because the response arrived made a full discovery cycle every five minutes with the identical list:
  // see listaIgual in addons.c.
  if (temAddonsRem) {
    int antes = addons_perfil_da_lista();
    if (addonsAplicar()) soAddons = 1;
    // The cycle of another profile was already discarded above: this list belongs to the active one.
    if (nAddonsRem > 0) {
      addons_marcar_da_conta(perfilDoCiclo);
      // #392: identical list, but so far marked as belonging to another profile.
      if (antes > 0 && antes != perfilDoCiclo) soAddons = 1;
    }
  }
  // This cycle's box has already been applied (or discarded): it does not count again.
  temAddonsRem = 0;
  spMarcar(SP_ADDONS);
  // A link made ON THIS TV wins over what the account sends: the server does not accept the push of "trakt" (400 22023), so the account's line may be an old, expired
  // token: applying it over the new one returned 401 on everything right after the person had just authorized.
  // "ON THIS TV" MEANS "OF THIS PROFILE ON THIS TV": the local link is per profile (trakt-p<N>.txt, traktauth.c) and traktauth_estado() is the active profile's. The account
  // credential of this cycle also belongs to the active profile (a cycle of another profile was already discarded above), so profile 2 without a local link receives the
  // Trakt of ITS OWN account, and never the local link of 1.
  // THE SAME CREDENTIAL AGAIN DOES NOT REBUILD. The account sends the Trakt token in EVERY cycle, and `remontar` was always on: one desc_repetir per sync, every five minutes
  // a full network cycle, and at startup the in-flight build was discarded ("rebuild requested mid-way") because of a credential it was already using.
  if (temTraktRem)  { if (traktauth_estado() != TRA_LIGADO && !traktauth_desconectado()) {
                        if (!trakt_credencial_igual(traktTok, nuvem_trakt_cliente())) {
                          trakt_definir(traktTok, nuvem_trakt_cliente()); remontar = 1; } }
                      else printf("[sync] trakt: vinculo local mantido, credencial da conta ignorada\n");
                      temTraktRem = 0; }
  if (temDebridRem) {
    // A refused publish keeps the batch. The next cycle of this profile
    // pulls it again; clearing here dropped keys that arrived mid-switch.
    if (debrid_aplicar_chaves_conta(&debridDoCiclo, sessaoDoCiclo))
      temDebridRem = 0;
  }
  if (temTmdb)      { desc_tmdb_definir(tmdbKey);   temTmdb = 0; }
  if (temMdb)       { extras_definir_chave(mdbKey); temMdb = 0; }
  spMarcar(SP_CRED);
  // The same application that may have happened early: the consumed boxes are empty, and they do not repeat the parse, the write or the rebuild.
  soFileiras |= aplicarEstruturaDaConta(1);
  // THE ACCOUNT LIBRARY. Reading and applying are separate steps on purpose: contalib_ler_biblioteca may REFUSE the response (empty remote list with a saved list:
  // section 1.6, rule 1), and in that case what is already in the catalog stays where it is.
  //
  // Does NOT turn on `remontar` or `soFileiras`: the account's items go to the end of the item vector and do not create or reorder any row. Requesting a rebuild here
  // would cost the whole network cycle for nothing, every five minutes: it was the mistake the catalog order had already made in this file.
  //
  // The "+" AND THE REMOVAL REACH THE ACCOUNT through the journal (contapend.c): read the whole list, apply only the gesture and push up with sync_push_library, never
  // the LOCAL list (section 1.6, rule 2). What the person removed and that has not yet left the account stays out here through the filter of contalib_aplicar_catalogo.
  if (temBibBlob && bibBlob) {
    int before = contalib_n(), kept = 0;
    for (int i = 0; i < before; i++) {
      const ContaLibItem *old = contalib_item(i);
      for (const char *p = js_raiz_array(bibBlob); p; p = js_prox(js_fim(p))) {
        char id[24];
        if (js_texto(p, js_fim(p), "content_id", id, sizeof id) && !strcmp(old->id, id)) {
          kept++; break;
        }
      }
    }
    int accepted = contalib_ler_biblioteca(bibBlob);
    if (accepted > 0) contalib_aplicar_catalogo();
    printf("[library-sync] source=account profile=%d effective=%d added=%d removed=%d kept=%d accepted=%d\n",
           perfilDoCiclo, ajustes_fonte_biblioteca(), accepted > 0 ? accepted - kept : 0,
           accepted > 0 ? before - kept : 0, accepted > 0 ? kept : before, accepted >= 0);
    free(bibBlob); bibBlob = NULL; temBibBlob = 0;
  }
  spMarcar(SP_BIBLIOTECA);
  // THE ACCOUNT'S WATCHED ITEMS, and only when Trakt is NOT up.
  //
  // This is what the web does: `shouldUseSupabaseWatchProgressSync` in js/core/profile/watchedItemsSyncService.js skips this whole sync when a provider (Trakt or
  // Simkl) is chosen. The reason here is concrete: the Trakt history is written by the app itself when the person marks something on the TV (trakt.c,
  // cat_historico_definir_id after the 2xx), and an old account line applied on top would undo that mark in the next cycle: the person would unmark a title and it
  // would come back marked on its own.
  //
  // Without Trakt, this is the ONLY source of "watched" the app has, and until now it did not exist: it was the same complaint from the issue, seen from another angle.
  if (temVistosBlob && vistosBlob) {
    unsigned rev = contalib_vistos_revisao();
    if (contalib_ler_vistos(vistosBlob) > 0 && !trakt_ativo())
      contalib_aplicar_vistos();
    free(vistosBlob); vistosBlob = NULL; temVistosBlob = 0;
    // The account's "up next" (issue #199) comes from these views. New views with no Trakt/Simkl up: the row is rebuilt, otherwise only the next cycle (10 min) would show them.
    if (rev != contalib_vistos_revisao() && !trakt_ativo() && !simkl_ativo())
      desc_refazer_continuar();
  }
  // THE ACCOUNT JOURNAL ON TOP of what came: what the person marked/unmarked here and is not yet in the account (or has just entered it) keeps counting on screen,
  // even after reopening the app with no network. What was already confirmed before this cycle leaves the journal: the pull above already reflects it.
  contapend_podar(cicloInicioMs);
  contapend_aplicar_local();
  // THE OLD LIST OF THIS TV (salvos.txt from before the per-profile list) goes up ONCE for the profile that received it, item by item through the journal, which reads
  // the account's list and only ADDS. It waits for that profile to be active.
  { int p = 0;
    if (sessao_logada() && salvos_migracao_conta(&p) && p == perfis_ativo() &&
        salvos_perfil_atual() == p) {
      int i, k = 0;
      for (i = 0; i < salvos_n(); i++) {
        const SalvoItem *it = salvos_item(i);
        if (it) k += contapend_lista(it->id, it->tipo, it->titulo, it->poster, 1);
      }
      salvos_migracao_conta_feita();
      printf("[sync] lista antiga do perfil %d: %d titulos entregues a conta\n", p, k);
      fflush(stdout);
      if (k) contapend_chutar();
    } }
  spMarcar(SP_VISTOS);
  // Network only when what to fetch changes. When both things change in the same cycle, the network cycle already rebuilds the rows at the end: there is nothing to add.
  // A new credential asks for the whole round again (the Trakt already read and the old one); only the addon list, not always: see desc_repetir_addons.
  if (remontar) desc_repetir_silencioso();   // sync: the person did not ask, no alert on the island
  else if (soAddons) desc_repetir_addons();
  else if (soFileiras) desc_remontar_fileiras();
  spMarcar(SP_REMONTAR); }
  int blobAplicado = 0, ajustesMudaram = 0;
  if (temAjustesBlob && ajustesBlob && !ajustes_edicao_perfil()) {
    ajustesMudaram = ajustes_aplicar_blob(ajustesBlob);
    blobAplicado = 1;
    // THE BLOB IS NOT RELEASED HERE (changed in #85): it is the base of the merge that goes up in the next cycle. Whoever releases it is the next pull, which replaces it, and the logout.
    temAjustesBlob = 0;
    aplicarAjustes = 0;   // from now on, what the person changes on the TV stays
    __atomic_store_n(&ajustesRestaurando, 0, __ATOMIC_RELEASE);
    ajustesDetectarMudancas();
  }
  // #187: one line per new blob (applied or protected) saying which language the TV asks TMDB for and what the account stores. The generation changes with each blob.
  { static unsigned relatado;
    if (ajustesBlob && ajustesBlobGeracao != relatado) {
      relatado = ajustesBlobGeracao;
      ajustes_tmdb_idioma_relatar(ajustesBlob);
      // #378: PROTECTED, the blob is not applied, but the account's subtitle and audio languages are not a setting of this TV: they are what "From the account" means, and
      // linguas.c no longer lets them override the local choice. Without this, whoever changed ANY setting was left with "From the account" = nothing.
      if (!blobAplicado && ajustesBlobPerfil == perfis_ativo())
        ajustes_idiomas_da_conta(ajustesBlob);
    } }
  spMarcar(SP_AJUSTES);
  // The account's progress: progresso.c decides line by line (local pending wins, otherwise the newest), keeps even what has no title in the catalog yet, and the
  // catalog receives only what was accepted. A newly accepted item redoes the row: without this, what the phone watched only showed up in "Continue watching" in the
  // next discovery cycle (issue #38).
  if (syncprog_aplicar(NULL) > 0 || (progressoAplicadoCedo && ajustesMudaram))
    desc_refazer_continuar();
  spMarcar(SP_PROGRESSO);
  spRelatar();
  if (estado == SYNC_PRONTO) ultimoOk = agoraMs;
  // The cycle stopped at the profile question did not ask anything: the server state stays the same as the previous cycle's.
  if (!cicloInterrompido) {
    foraHttp = foraCiclo;
    usandoCopia = copiaCiclo > 0;
    copiaQuando = copiaQuandoCiclo;
    addonsFora = addonsCiclo;
  }
  if (!cicloInterrompido) {
    perfilAplicado = perfilDoCiclo;
    PRONTO_PUBLICAR(estruturaSessaoAplicada, sessaoDoCiclo);
    PRONTO_PUBLICAR(estruturaPerfilAplicado, perfilDoCiclo);
    PRONTO_PUBLICAR(estruturaAplicada, 1);
  }
  // THE ROUND REQUESTED WITH THE THREAD ALIVE. Only when it serves some purpose: the cycle that ended stopped at the profile question (and the question has already been
  // answered) or pulled for a profile that is no longer the active one. When the person answers during perfis_puxar, the cycle itself continues in full with the chosen
  // profile: repeating it there would be the network cycle twice for nothing.
  // THE REQUEST FROM THE "Sync add-ons" BUTTON (#360). The cycle that carried it has ended: it compares the lists and leaves the result for the screen. A cycle already in the
  // air when the button was pressed does not count (manualRodando=0): it asks for another.
  if (manualPedido && !cicloInterrompido) {
    if (!manualRodando) { sync_iniciar(); if (!manualRodando) { manualPedido = 0; manualResultado = 3; } }
    else {
      static AddonRemoto depois[SY_ADD_MAX];
      int nd = addons_exportar(depois, SY_ADD_MAX);
      addons_diferenca(manualAntes, manualAntesN, depois, nd, &manualAdd, &manualRem, &manualMud);
      manualPedido = manualRodando = 0;
      manualResultado = (estado == SYNC_FALHOU || foraHttp || addonsLidosCiclo != 1) ? 3
                      : 2;
      printf("[sync] add-ons a mao: +%d -%d ~%d (resultado %d)\n",
             manualAdd, manualRem, manualMud, manualResultado);
    }
  }
  if (pedidoComFioVivo) {
    pedidoComFioVivo = 0;
    if ((cicloInterrompido && !perfis_precisa_escolher()) ||
        (!cicloInterrompido && perfilDoCiclo != perfis_ativo()))
      sync_iniciar();
  }
}

int  sync_servidor_fora(void) { return foraHttp; }
int  sync_usando_copia(void)  { return foraHttp && usandoCopia; }
long sync_copia_quando(void)  { return copiaQuando; }
int  sync_addons_fora(void)   { return foraHttp ? addonsFora : 0; }
SyncEstado  sync_estado(void)      { return estado; }
int sync_manual_addons(void) {
  if (!sessao_logada()) return 0;
  if (manualPedido) return 1;   // a request is already in the air: the button does not stack another
  if (nuvem_freio_ativo()) { manualResultado = 3; return 1; }
  manualAntesN = addons_exportar(manualAntes, SY_ADD_MAX);
  manualPedido = 1; manualRodando = 0; manualResultado = 0;
  sync_iniciar();
  if (!fioVivo) { manualPedido = 0; manualResultado = 3; }
  return 1;
}
int sync_manual_addons_rodando(void) { return manualPedido; }
int sync_manual_addons_estado(int *add, int *rem, int *mud) {
  int r;
  if (manualPedido) return 1;
  r = manualResultado;
  if (r >= 2) {
    if (add) *add = manualAdd;
    if (rem) *rem = manualRem;
    if (mud) *mud = manualMud;
    manualResultado = 0;
  }
  return r;
}
// The fixed phrases (the summary keeps the Portuguese) go through the table here; the ones with numbers were already built with the translated format.
const char *sync_resumo(void) {
  static char saida[260];
  char sufixo[64] = "";
  SyncResumo r;
  pthread_mutex_lock(&resumoTrava); r = resumoDados; pthread_mutex_unlock(&resumoTrava);
  switch (r.tipo) {
    case RES_FORA_COPIA:
      snprintf(saida, sizeof saida, i18n("servidor da conta fora do ar (HTTP %d) · usando a cópia de %s"),
               r.http, r.data);
      return saida;
    case RES_FORA_SEM:
      snprintf(saida, sizeof saida, i18n("servidor da conta fora do ar (HTTP %d) · sem cópia salva"), r.http);
      return saida;
    case RES_CICLO:
      if (r.pend > 0) snprintf(sufixo, sizeof sufixo, i18n(" · %d pendentes"), r.pend);
      snprintf(saida, sizeof saida,
               i18n("%d addons · %d progressos · %d vistos · %d na lista · %d coleções%s%s"),
               r.n[0], r.n[1], r.n[2], r.n[3], r.n[4],
               r.trakt ? " · Trakt" : "", sufixo);
      return saida;
    default:
      // i18n returns the entry itself when there is no translation: copies it to `saida`, never a pointer to the summary that the thread rewrites.
      snprintf(saida, sizeof saida, "%s", i18n(r.fixo));
      return saida;
  }
}
unsigned    sync_ultimo_ok(void)   { return ultimoOk; }
// Push only progress during playback; the full catalog sync stays deferred.
static int pontoEmVoo;
static struct { int perfil; uint64_t sessao; } pontoPedido;
static void *empurrarPonto(void *arg) {
  (void)arg;
  syncprog_empurrar_sessao(pontoPedido.perfil, pontoPedido.sessao);
  __atomic_store_n(&pontoEmVoo, 0, __ATOMIC_RELEASE);
  return NULL;
}
void sync_sujar_progresso(void) {
  sujoProgresso = 1;
  if (!sessao_logada() || !ajustes_hist_conta() || nuvem_freio_ativo() ||
      __atomic_exchange_n(&pontoEmVoo, 1, __ATOMIC_ACQUIRE)) return;
  pontoPedido.perfil = perfis_ativo();
  pontoPedido.sessao = nv_perfil_sessao_ler();
  pthread_t fioPonto;
  if (pthread_create(&fioPonto, NULL, empurrarPonto, NULL) == 0) pthread_detach(fioPonto);
  else __atomic_store_n(&pontoEmVoo, 0, __ATOMIC_RELEASE);
}
// Addon flag state, per account (see addonsAplicar for the merge order):
//  - CC_ADDONS_TOGGLES, keyed by the ACTIVE profile: each addon the user
//    toggled, until the account acknowledges that row (PATCH 2xx) or drops it.
//    It wins every merge and survives restart; nothing else is ever queued.
//  - CC_ADDONS_APLICADOS, keyed by the addon profile: last merged list. A
//    toggle updates only that flag, and only when the snapshot already exists,
//    so a package or foreign list never seeds membership.
void sync_sujar_addons(const char *url) {
  static AddonRemoto local[SY_ADD_MAX], lista[SY_ADD_MAX];
  static char buf[SY_URL_LEITURA];
  char usuario[80];
  int perfil = perfis_ativo(), perfilAddons = perfis_ativo_addons();
  unsigned geracao = contacache_geracao();
  if (!url || !sessao_logada()) return;
  // A list left in memory by another profile is not this profile's state.
  int donoLista = addons_perfil_da_lista();
  if (donoLista && donoLista != perfil) return;
  snprintf(usuario, sizeof usuario, "%s", sessao_usuario());
  pthread_mutex_lock(&addonsToggleTrava);
  int n = addons_exportar(local, SY_ADD_MAX);
  int i = addonsAchar(local, n, url);
  if (i >= 0) {
    char *c = contacache_ler(CC_ADDONS_TOGGLES, perfil, usuario, NULL);
    int np = c ? lerAddonsPara(c, lista, buf) : 0, k = addonsAchar(lista, np, url);
    free(c);
    if (k < 0 && np < SY_ADD_MAX) k = np++;
    if (k >= 0) lista[k] = local[i];
    addonsGuardar(CC_ADDONS_TOGGLES, lista, np, perfil, usuario, geracao);
    c = contacache_ler(CC_ADDONS_APLICADOS, perfilAddons, usuario, NULL);
    int nb = c ? lerAddonsPara(c, lista, buf) : 0;
    free(c);
    if ((k = addonsAchar(lista, nb, url)) >= 0) {
      lista[k].ativo = local[i].ativo;
      addonsGuardar(CC_ADDONS_APLICADOS, lista, nb, perfilAddons, usuario, geracao);
    }
  }
  pthread_mutex_unlock(&addonsToggleTrava);
}
// Casa (2026-12-12): see sync.h. Main thread only.
int sync_editar_addon(const char *de, const char *para, const char *nome) {
  static AddonRemoto l[SY_ADD_MAX], aux[SY_ADD_MAX];
  static AddonEdicao ed[SY_ED_MAX], nova;
  static char buf[SY_URL_LEITURA];
  char usuario[80], base[NV_ADDON_URL_MAX];
  int perfil = perfis_ativo(), perfilAddons = perfis_ativo_addons(), n, ne, i, k;
  unsigned geracao = contacache_geracao();
  int donoLista = addons_perfil_da_lista();
  // Local-only mode (sessao.h): the same checks, then the list changes on this TV only.
  int local = !sessao_logada() && sessao_local();
  if (!local && (!sessao_logada() || (donoLista && donoLista != perfil))) return SYNC_ADD_SEM_CONTA;
  memset(&nova, 0, sizeof nova);
  snprintf(nova.a.nome, sizeof nova.a.nome, "%s", nome && *nome ? nome : "Addon");
  if (para) {
    if (strncasecmp(para, "http://", 7) && strncasecmp(para, "https://", 8) && strncasecmp(para, "stremio://", 10))
      return SYNC_ADD_INVALIDO;
    if (!nv_addon_url_guardar(nova.a.nome, para, nova.a.url, sizeof nova.a.url)) return SYNC_ADD_INVALIDO;
    nv_addon_base(nova.a.url, base, sizeof base);
    if (!base[0] || !strstr(base, "://") || !strstr(base, "://")[3]) return SYNC_ADD_INVALIDO;
    if (de) snprintf(nova.de, sizeof nova.de, "%s", de);
    nova.a.ativo = 1;
  } else if (de) snprintf(nova.a.url, sizeof nova.a.url, "%s", de);
  else return SYNC_ADD_INVALIDO;
  n = addons_exportar(l, SY_ADD_MAX);
  i = addonsAchar(l, n, nova.a.url);
  if (para && i >= 0) return SYNC_ADD_REPETIDO;
  if (para && !de && n >= SY_ADD_MAX) return SYNC_ADD_CHEIO;
  if (!para && i < 0) return SYNC_ADD_INVALIDO;
  // An empty list is refused everywhere (it looks like a failed read), so the last one stays.
  if (!para && n <= 1) return SYNC_ADD_ULTIMO;
  if (local) {
    n = edicoesAplicar(&nova, 1, l, n);
    if (!addons_definir_lista(l, n)) return SYNC_ADD_INVALIDO;
    addonslocal_gravar();
    return SYNC_ADD_OK;
  }
  snprintf(usuario, sizeof usuario, "%s", sessao_usuario());

  pthread_mutex_lock(&addonsToggleTrava);
  // One edit per address: the last one wins. Changing an address that had not gone up yet is still
  // the same edit, with the newer address.
  ne = edicoesLer(perfilAddons, usuario, ed);
  for (i = k = 0; i < ne; i++) {
    int mesma = addonsAchar(&ed[i].a, 1, nova.a.url) == 0;
    int encadeada = ed[i].a.ativo && de && addonsAchar(&ed[i].a, 1, de) == 0;
    if (encadeada) {
      if (ed[i].de[0] && para) memcpy(nova.de, ed[i].de, sizeof nova.de);
      // Removing an address whose change had not gone up: what must leave is the old one too.
      else if (ed[i].de[0]) {
        AddonEdicao velha = ed[i];
        memcpy(velha.a.url, velha.de, sizeof velha.a.url); velha.de[0] = 0; velha.a.ativo = 0;
        ed[k++] = velha;
      }
      continue;
    }
    if (mesma) continue;
    if (k != i) ed[k] = ed[i];
    k++;
  }
  ne = k;
  if (ne >= SY_ED_MAX) { pthread_mutex_unlock(&addonsToggleTrava); return SYNC_ADD_CHEIO; }
  ed[ne++] = nova;
  if (!edicoesGravar(perfilAddons, usuario, ed, ne, geracao)) {
    pthread_mutex_unlock(&addonsToggleTrava);
    return SYNC_ADD_INVALIDO;
  }
  { // An on/off still waiting for the old row must not land on the new one.
    char *c = contacache_ler(CC_ADDONS_TOGGLES, perfil, usuario, NULL);
    int np = c ? lerAddonsPara(c, aux, buf) : 0;
    free(c);
    for (i = k = 0; i < np; i++)
      if (addonsAchar(&aux[i], 1, nova.a.url) < 0 && (!de || addonsAchar(&aux[i], 1, de) < 0)) {
        if (k != i) aux[k] = aux[i];
        k++;
      }
    if (k < np) addonsGuardar(CC_ADDONS_TOGGLES, aux, k, perfil, usuario, geracao);
    // The snapshot restored at startup follows, when there is one.
    c = contacache_ler(CC_ADDONS_APLICADOS, perfilAddons, usuario, NULL);
    np = c ? lerAddonsPara(c, aux, buf) : 0;
    free(c);
    if (np) {
      k = edicoesAplicar(&nova, 1, aux, np);
      if (k) addonsGuardar(CC_ADDONS_APLICADOS, aux, k, perfilAddons, usuario, geracao);
    }
  }
  pthread_mutex_unlock(&addonsToggleTrava);
  n = edicoesAplicar(&nova, 1, l, n);
  addons_definir_lista(l, n);
  if (donoLista) addons_marcar_da_conta(perfil);
  sync_iniciar();
  return SYNC_ADD_OK;
}
// Provider that the server refused with "Unsupported provider credential": today's server does not store trakt/simkl, and the answer does not change until the app
// restarts. Asking again on every token renewal was a 400 in the log per cycle, always the same. It notes the provider and stops asking in this session; the link stays
// valid on this TV, saved on disk.
#define SY_CRED_RECUSADAS 4
static char credRecusada[SY_CRED_RECUSADAS][16];
static int nCredRecusadas;
// sync_empurrar_credencial runs on its own thread (credfio.c, #203), trakt and simkl may be in the air together: the list and the refusal file need a lock. Never held
// during the network.
static pthread_mutex_t credTrava = PTHREAD_MUTEX_INITIALIZER;

// The refusal also goes to DISK (cred-recusada.txt, "provider epoch"), for 7 days: session memory alone let every startup repeat the same 400 (D1 from 22/09 to 05/10: 18
// people). After 7 days it asks again, in case the server starts accepting it.
#define SY_CRED_VALE_S (7L * 24L * 3600L)
static int credDiscoLido;

static void credLerDisco(void) {
  char *t, *p;
  if (credDiscoLido) return;
  credDiscoLido = 1;
  t = dados_ler("cred-recusada.txt");
  for (p = t; p && *p; ) {
    char prov[16]; long quando;
    if (sscanf(p, "%15s %ld", prov, &quando) == 2 && (long)time(NULL) - quando < SY_CRED_VALE_S &&
        (long)time(NULL) - quando >= 0 && nCredRecusadas < SY_CRED_RECUSADAS)
      snprintf(credRecusada[nCredRecusadas++], sizeof credRecusada[0], "%s", prov);
    p = strchr(p, '\n');
    if (p) p++;
  }
  free(t);
}

static void credGravarDisco(void) {
  char buf[SY_CRED_RECUSADAS * 40 + 1];
  int i, n = 0;
  for (i = 0; i < nCredRecusadas; i++)
    n += snprintf(buf + n, sizeof buf - (size_t)n, "%s %ld\n", credRecusada[i], (long)time(NULL));
  buf[n] = 0;
  dados_gravar("cred-recusada.txt", buf);
}

static int credJaRecusada(const char *provider) {
  int i, r = 0;
  pthread_mutex_lock(&credTrava);
  credLerDisco();
  for (i = 0; i < nCredRecusadas && !r; i++)
    if (!strcmp(credRecusada[i], provider)) r = 1;
  pthread_mutex_unlock(&credTrava);
  return r;
}

int sync_credencial_pedido(SyncCredencialPedido *pedido) {
  if (!pedido || !sessao_logada()) return 0;
  memset(pedido, 0, sizeof *pedido);
  pedido->sessao = nv_perfil_sessao_ler();
  pedido->perfil = perfis_ativo();
  snprintf(pedido->usuario, sizeof pedido->usuario, "%s", sessao_usuario());
  return pedido->usuario[0] && nv_perfil_sessao_atual(pedido->sessao);
}

static int credencialPedidoAtual(const SyncCredencialPedido *pedido) {
  return pedido && sessao_logada() && pedido->perfil == perfis_ativo() &&
         !strcmp(pedido->usuario, sessao_usuario()) &&
         nv_perfil_sessao_atual(pedido->sessao);
}

int sync_empurrar_credencial_pedido(const SyncCredencialPedido *pedido,
                                  const char *provider, const char *credJson) {
  Jsw w;
  char *r, token[3000];
  int st = 0, ok;
  if (!credencialPedidoAtual(pedido) || !provider || !*provider || !credJson || !*credJson) return 0;
  // -1, like any 4xx refusal: whoever called closes the pending item.
  if (credJaRecusada(provider)) return -1;
  jsw_iniciar(&w);
  jsw_obj_ini(&w);
  jsw_ci(&w, "p_profile_id", pedido->perfil);
  jsw_cs(&w, "p_origin_client_id", dados_cliente_id());
  jsw_chave(&w, "p_credentials");
  jsw_arr_ini(&w);
  jsw_obj_ini(&w);
  jsw_cs(&w, "provider", provider);
  jsw_chave(&w, "credential_json");
  jsw_bruto(&w, credJson);
  jsw_obj_fim(&w);
  jsw_arr_fim(&w);
  jsw_obj_fim(&w);
  if (!sessao_token_copiar(token, sizeof token) || !credencialPedidoAtual(pedido)) {
    memset(token, 0, sizeof token);
    jsw_livre(&w);
    return 0;
  }
  r = nuvem_rpc_com("sync_push_provider_credentials", jsw_texto_final(&w), token, &st);
  memset(token, 0, sizeof token);
  jsw_livre(&w);
  if (!credencialPedidoAtual(pedido)) { free(r); return 0; }
  ok = ok2xx(r, st) ? 1 : (st >= 400 && st < 500 ? -1 : 0);
  if (!ok2xx(r, st)) {
    printf("[sync] push de credencial %s falhou (HTTP %d): %.200s\n", provider, st, r ? r : "");
    if (st == 400 && r && strstr(r, "Unsupported provider")) {
      int anotou = 0;
      pthread_mutex_lock(&credTrava);
      if (nCredRecusadas < SY_CRED_RECUSADAS) {
        snprintf(credRecusada[nCredRecusadas++], sizeof credRecusada[0], "%s", provider);
        credGravarDisco();
        anotou = 1;
      }
      pthread_mutex_unlock(&credTrava);
      if (anotou) printf("[sync] servidor nao aceita credencial %s: nao tento de novo por 7 dias\n", provider);
    }
  } else printf("[sync] credencial %s guardada na conta\n", provider);
  free(r);
  return ok;
}

int sync_empurrar_credencial(const char *provider, const char *credJson) {
  SyncCredencialPedido pedido;
  return sync_credencial_pedido(&pedido)
       ? sync_empurrar_credencial_pedido(&pedido, provider, credJson) : 0;
}

void sync_reaplicar_ajustes(void) {
  ajustesTemLocal = 0;
  cat_historico_contexto(sessao_usuario(), perfis_ativo());
  // The account or the active profile changed: releases the pins of both groups so that each surface then publishes the set belonging to the new context.
  cachearte_limpar_referencias();
  aplicarAjustes = 1;
  __atomic_store_n(&ajustesRestaurando, 1, __ATOMIC_RELEASE);
  // Conta manda de novo: a protecao local deixa de valer ate a pessoa mexer.
  dados_apagar(SY_AJUSTES_LOCAIS);
  // THE UPLOAD PENDING ALSO FALLS WITH IT. This function is called on entering and on SWITCHING PROFILE: a pending change of the previous profile, pushed after the switch,
  // would write one profile's values into the other profile's blob. The account now decides; if the person changes something again, it is marked again.
  sujoAjustes = 0;
  // The old base belongs to the old profile. Releasing it here also prevents a push from the first cycle from merging over another profile's blob.
  if (nv_perfil_sessao_travar(nv_perfil_sessao_ler())) {
    free(ajustesBlob);
    ajustesBlob = NULL;
    temAjustesBlob = 0;
    nv_perfil_sessao_destravar();
  }
  // The account's languages belonged to the old profile: until the new blob arrives, "From the account" has no language (#378, review).
  ajustes_idiomas_da_conta(NULL);
}

// The local pending change of a profile that is not active. Only the active profile uses SY_AJUSTES_LOCAIS; the others keep their mark here until they come back.
static void nomeLocaisPerfil(char *dst, size_t tam, int perfil) {
  snprintf(dst, tam, "ajustes-locais-p%d.txt", perfil);
}

// 2.1: a copy of settings made by another profile (admin) leaves the pending change written to the destination profile. It never goes up now: only when that profile is
// the active one (sync_trocar_perfil) and the merge has its blob.
void sync_marcar_ajustes_pendentes_perfil(int perfil) {
  char nome[40];
  if (perfil <= 0) return;
  if (perfil == perfis_ativo()) { sync_proteger_ajustes_locais(); return; }
  nomeLocaisPerfil(nome, sizeof nome, perfil);
  dados_gravar(nome, "1\n");
}


void sync_trocar_perfil(int antes) {
  int depois = perfis_ativo();
  char nome[40], *t;
  int pendente;
  ajustes_edicao_encerrar();   // 2.1: never switch profile with another profile's edit in progress
  if (antes <= 0 || antes == depois) { sync_reaplicar_ajustes(); return; }
  ajustes_migrar_escopo();   // 2.1: no-op after the first time; before saving what goes out
  // 1. WHAT GOES OUT. The in-memory values are still its: the switch has just happened and nothing has been applied since then.
  ajustes_perfil_guardar(antes);
  nomeLocaisPerfil(nome, sizeof nome, antes);
  t = dados_ler(SY_AJUSTES_LOCAIS);
  pendente = (t && t[0] == '1') || sujoAjustes;
  free(t);
  if (pendente) dados_gravar(nome, "1\n");
  else dados_apagar(nome);
  // 2. Load this profile over independent defaults, including partial files.
  ajustes_perfil_padrao();
  ajustes_perfil_restaurar(depois);
  // 3. The account is in charge again (the new profile's blob), and the base and the pending change of the previous profile fall: see sync_reaplicar_ajustes.
  sync_reaplicar_ajustes();
  // 4. ...UNLESS THIS PROFILE HAS A LOCAL CHANGE THAT NEVER WENT UP. It counts again as if the person had never switched: the account's blob is not applied on top,
  // and the change goes up in the next cycle merged into THIS profile's blob (without a blob, nothing goes up: empurrarAjustes).
  nomeLocaisPerfil(nome, sizeof nome, depois);
  t = dados_ler(nome);
  if (t && t[0] == '1') {
    aplicarAjustes = 0;
    __atomic_store_n(&ajustesRestaurando, 0, __ATOMIC_RELEASE);
    dados_gravar(SY_AJUSTES_LOCAIS, "1\n");
    sujoAjustes = 1;
    printf("[sync] perfil %d tinha ajustes desta TV sem subir: mantidos\n", depois);
    fflush(stdout);
  }
  free(t);
  dados_apagar(nome);
  perfilAplicado = 0;
  PRONTO_PUBLICAR(estruturaAplicada, 0);
  __atomic_store_n(&estruturaCedo, 0, __ATOMIC_RELAXED);
  syncprog_esquecer();
}

void sync_abrir_sessao(int antes) {
  NvPerfilSessao sessao = nv_perfil_sessao_ler();
  visto_iniciar();
  char *c;
  if (antes > 0 && antes != perfis_ativo()) sync_trocar_perfil(antes);
  // A fresh opening of the same profile also starts a new history map.
  if (nv_perfil_sessao_travar(sessao)) {
    contalib_esquecer();
    vistoep_esquecer();
    cat_historico_contexto("", 0);
    cat_historico_contexto(sessao_usuario(), perfis_ativo());
    nv_perfil_sessao_destravar();
  }
  perfilAplicado = 0;
  PRONTO_PUBLICAR(estruturaAplicada, 0);
  __atomic_store_n(&estruturaCedo, 0, __ATOMIC_RELAXED);
  syncprog_esquecer();
  catordemCachePerfil = -1;
  addonsRestauradosPerfil = 0;
  addonsRestauradosUsuario[0] = 0;
  extras_abrir_sessao();
  desc_abrir_sessao();
  // Validated account/profile envelopes restore only this profile's private
  // data. They remain useful while a cancelled older worker finishes HTTP.
  c = contacache_ler(CC_BIBLIOTECA, perfis_ativo(), sessao_usuario(), NULL);
  if (c) { contalib_ler_biblioteca(c); free(c); }
  c = contacache_ler(CC_VISTOS, perfis_ativo(), sessao_usuario(), NULL);
  if (c) { contalib_ler_vistos(c); if (!trakt_ativo()) contalib_aplicar_vistos(); free(c); }
  c = contacache_ler(CC_COLECOES, perfis_ativo(), sessao_usuario(), NULL);
  if (c) { colfileiras_receber(c); free(c); }
  contapend_aplicar_local();
}

int sync_perfil_pronto(void) {
  return !fioVivo && perfilAplicado == perfis_ativo();
}

int sync_home_fontes_prontas(void) {
  return PRONTO_LER(estruturaAplicada) &&
         PRONTO_LER(estruturaPerfilAplicado) == perfis_ativo() &&
         nv_perfil_sessao_atual(PRONTO_LER(estruturaSessaoAplicada));
}

void sync_proteger_ajustes_locais(void) {
  // Cloud wins while a login/profile restore is pending, including retries.
  if (sessao_logada() && __atomic_load_n(&ajustesRestaurando, __ATOMIC_ACQUIRE)) return;
  aplicarAjustes = 0;
  dados_gravar(SY_AJUSTES_LOCAIS, "1\n");
  // AND MARKS IT TO GO UP (#85). The two things go together on purpose: the protection holds the account's blob UNTIL the push happens, and the push is what resolves
  // the divergence at the source. If the push works, both say the same thing; if the server does not have the function or the network is down, the protection remains
  // the only defense, and that is why it was not removed.
  sujoAjustes = 1;
}

void sync_esquecer_usuario(void) {
  ajustesTemLocal = 0;
  // Reject old worker publications before any private cache is purged.
  perfis_invalidar_sessao();
  cat_historico_contexto("", 0);
  // The order matters little, but the SET does: each line here corresponds to something that survived the logout.
  catordem_esquecer();
  catordem_cache_esquecer();
  catordemCachePerfil = -1;
  // The account's copies (#215): addons with a debrid key in the URL, library, views and collections of the person who left.
  contacache_esquecer();
  foraHttp = usandoCopia = addonsFora = 0;
  copiaQuando = 0;
  pedidoComFioVivo = 0;
  homeestado_esquecer();
  cachearte_limpar_referencias();
  // THE CATALOG CACHE TOO. It stores the assembled catalog of the account that left (watchlist, continue watching, friends feed with name and avatar) and, worse, the `base`
  // of each row, which in Xperience carries a JWT inside the path (catalogo.h:236). Without this line, the next opening showed the home of whoever left until the network
  // replaced it, with their credential on disk.
  //
  // The cache also refuses by itself when the user does not match the header, but refusing only serves whoever OPENS; deleting is what removes the file from the device.
  cat_apagar_cache();
  // O texto/arte localizados guardados (loc-texto.txt, #213) tambem.
  desc_loc_apagar();
  // The map of watched episodes is from the account that left, like everything else.
  vistoep_esquecer();
  // The account journal leaves MEMORY; the file (per user, ids only) stays for when THIS person comes back, and what has not yet gone up is not lost.
  contapend_esquecer();
  free(catHomeBlob);
  catHomeBlob = NULL;
  temCatHomeBlob = 0;
  // The library and the views of the previous account. On a living-room TV this is not a detail: without this line, the next person to log in would see the saved films list
  // of whoever left on their Library screen.
  contalib_esquecer();
  // THE LOCAL SAVED LIST, for the same reason as the line above and with an aggravating factor: it does not depend on any account to exist, so without this call it would survive the
  // logout on disk and the next person would open the BLUE key panel with the films of whoever left.
  salvos_esquecer();
  // As categorias e o jeito de ver os Salvos (salvosorg.h) vao junto.
  sorg_esquecer();
  // The taste map of Explorar is derived from the history of whoever left.
  mapa_esquecer();
  // AND THE AGENDA: the calendar and the reminders are the series list of whoever left, with the day each one comes back. Same argument as the saved items, with the
  // aggravating factor that the Agenda screen shows that whole list at once.
  agenda_esquecer();
  // And the programme reminders from the guide, for the same reason.
  lembrete_esquecer_todos();
  // AND THE RECOMMENDATIONS, for the same reason with an aggravating factor of their own: they carry the NAME of whoever sent them. Without this line the next person to log in
  // would open the Social tab with the friends list of whoever left.
  recomenda_esquecer_conta();
  // AND THE REMEMBERED SOURCE OF EACH TITLE. It is not exactly a secret, but it says what the person watched and in which language, and, like the saved list, it does not depend
  // on any account to exist, so without this line it would survive the logout on disk and start driving the playback of the next person.
  fontepref_esquecer();
  // AND THE SAVED LINKS ("Reusar o ultimo link", fontevolta.h): on disk, in practice a debrid link and a credential.
  fontevolta_esquecer_tudo();
  // E A LEGENDA ESCOLHIDA A MAO (2.0.3): o idioma e os titulos de quem saiu.
  legmem_esquecer();
  // E A FAIXA DE AUDIO ESCOLHIDA A MAO (audiomemoria.h), pela mesma razao.
  audiomem_esquecer();
  // AND THE ART CHOSEN BY HAND (#142): it says what the person opened and saved, and without this line the next account would inherit the photos of whoever left.
  arteesc_esquecer();
  // AND THE RECENT SEARCHES. They do not go up to the account (they belong to this device), but they are what the person searched for: the next person to log in would open Search
  // with the list of whoever left in the pills, one OK away from repeating each one.
  buscasrec_esquecer();
  free(bibBlob);    bibBlob = NULL;    temBibBlob = 0;
  free(vistosBlob); vistosBlob = NULL; temVistosBlob = 0;
  // colBlob has been left out of this list since it was created, next to a catHomeBlob that was already released. A cycle that ended just before the logout left the collections
  // of the previous account waiting for the next sync_passo, which would apply them in the next session.
  free(colBlob);    colBlob = NULL;    temColBlob = 0;
  addons_esquecer();
  plugins_esquecer();
  desc_esquecer();   // releases the manifest cache of the account that left
  debrid_esquecer();
  // The IPTV portal goes too, and it must: the MAC authenticates the subscription of WHOEVER LEFT. Leaving the file on the device would hand that person's paid access to the
  // next person who logged in on this TV.
  iptv_contas_esquecer_todas();
  stalker_fontes_invalidar(); m3u_fontes_invalidar(); xtream_fontes_invalidar();
  /* Credentials and caches of every native account/profile were removed. */   // same reason: username and password are the subscription of whoever left
  guia_fonte_esquecer("st"); guia_fonte_esquecer("xt");
  servidores_esquecer_todos();   // personal-server tokens of every profile on this TV
  trakt_esquecer();
  // The per-profile settings saved on this TV (and their pending changes) belong to the account that left: the next account does not start from them.
  ajustes_perfil_esquecer();
  { char nome[40]; int i;
    for (i = 1; i <= 32; i++) { nomeLocaisPerfil(nome, sizeof nome, i); dados_apagar(nome); } }
  perfilAplicado = 0;
  perfis_esquecer();
  perfil_infantil_esquecer();   // tambem apaga as marcas de ajustes travados
  prog_esquecer_tudo();
  perfilcont_esquecer();
  psparede_esquecer();   // each profile's wall (the "Films" background) belongs to the account that left
  syncprog_esquecer();
  __atomic_store_n(&progressoCedo, 0, __ATOMIC_RELAXED);
  __atomic_store_n(&estruturaCedo, 0, __ATOMIC_RELAXED);
  PRONTO_PUBLICAR(estruturaAplicada, 0);
  progressoAplicadoCedo = 0;

  // The boxes that the thread fills too: a cycle that ended just before the logout would apply the previous account's addons in the next sync_passo.
  memset(addonsRem, 0, sizeof addonsRem);
  nAddonsRem = 0; temAddonsRem = 0; __atomic_store_n(&addonsCedo, 0, __ATOMIC_RELAXED);
  traktTok[0] = 0; temTraktRem = 0;
  memset(tmdbKey, 0, sizeof tmdbKey); temTmdb = 0;
  memset(mdbKey, 0, sizeof mdbKey);   temMdb = 0;
  cVistos = cBiblio = cColecoes = 0;
  temAjustesPerfil = temCatHome = 0;
  estado = SYNC_PARADO;
  ultimoOk = 0;
  sujoProgresso = 0; sujoAjustes = 0;
  // A request from the addons button (#360) in the air belongs to the account that left.
  manualPedido = manualRodando = manualResultado = 0;
  addonsEsquecer();
  addonsRestauradosPerfil = 0; addonsRestauradosUsuario[0] = 0;
  free(ajustesBlob);
  ajustesBlob = NULL;
  temAjustesBlob = 0;
  aplicarAjustes = 1;
  __atomic_store_n(&ajustesRestaurando, 1, __ATOMIC_RELEASE);
  dados_apagar(SY_AJUSTES_LOCAIS);
  resumoFixo("sem conta");
  printf("[sync] dados do usuario apagados deste aparelho\n");
}

void        sync_encerrar(void)    { }
