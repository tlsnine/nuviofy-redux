// Supabase transport, knowing nothing about the session.
//
// FACT read in the web app (js/data/remote/supabase/supabaseApi.js): ALL sync goes through a single form:
// POST to /rest/v1/rpc/<function> with a JSON body and two headers, `apikey` and `Authorization`. There is
// no WebSocket and no SDK: what the native side needs is POST with headers (rede.c already has it) and JSON
// (js.c reads, jsw.c writes). That is why this module fits in a dozen lines instead of requiring a library.
//
// Whoever picks the Bearer is whoever calls. This layer does NOT know the session token on purpose: sessao.c
// decides between the anonymous key and the user's token, and the rule "401 means renew and repeat" lives
// there. Splitting it this way avoids the obvious circular dependency (the session needs HTTP, and HTTP
// would need the session).
#ifndef NV_NUVEM_H
#define NV_NUVEM_H

// Reads the configuration. The order is: build values (-DNV_SUPABASE_URL and -DNV_SUPABASE_ANON_KEY,
// generated from local.properties by tools/env.sh) and, if it exists, `art/nuvem.txt` overriding them: the
// file is for development, not for the package. Format: three lines, url / anon key / login base.
// Returns 1 when there is a url and a key.
int nuvem_configurar(const char *dirArte);

// ACTIVE ENDPOINT AT RUNTIME (self-hosted server, servidor.c). `url` NULL goes back to the
// defaults captured by nuvem_configurar (build values / art/nuvem.txt = "Nuvio Cloud").
// Only call it while signed out: the caller wipes the previous account first (servidor.c),
// so no token from one server is ever sent to another.
void        nuvem_definir(const char *url, const char *chave, const char *baseLogin);
int         nuvem_modo_proprio(void);    // 1 when a self-hosted server is active
int         nuvem_padrao_pronto(void);   // 1 when the build has its own (cloud) server
const char *nuvem_padrao_url(void);
const char *nuvem_padrao_anon(void);
// 1 for a Supabase publishable key (sb_publishable_...), which is not a JWT and so never goes
// as a Bearer: without a user token such requests carry only `apikey`.
int         nuvem_chave_publicavel(const char *chave);

int         nuvem_pronta(void);
const char *nuvem_url(void);
const char *nuvem_anon(void);
// Base of the web page the person opens on the phone to authorize the TV (TV_LOGIN_WEB_BASE_URL in the
// web). "" when not configured.
const char *nuvem_base_login(void);
// Client id of the APP at Trakt (not the person's). It comes compiled in, as in the web app; the user's
// token comes from the sync.
const char *nuvem_trakt_cliente(void);
// Secret of the APP at Trakt. Only the device code flow needs it, when exchanging the code for the token;
// no other call uses it.
const char *nuvem_trakt_segredo(void);
// Key and app name at Simkl. Simkl does not use a secret: both go in the QUERY of every request, and
// without them the answer is an error with no explanation.
const char *nuvem_simkl_cliente(void);
const char *nuvem_simkl_app(void);

// POST with an explicit Bearer. Returns the body (freed by the caller) or NULL when the request did not even
// go out. `status` receives the HTTP code, 0 when there was no response. The error body COMES BACK: it is
// there that PostgREST says which function does not exist, and that string is the only way to tell "old
// server" from "wrong parameter".
char *nuvem_post(const char *caminho, const char *corpoJson,
                 const char *bearer, int *status);

// Transport failure of the last nuvem_post/nuvem_tabela on this thread ("curl 35"), "" if there was none.
const char *nuvem_ultimo_erro(void);

// Atalho para /rest/v1/rpc/<funcao>.
char *nuvem_rpc_com(const char *funcao, const char *corpoJson,
                    const char *bearer, int *status);

// GET on /rest/v1/<table>?<query>. MEASURED: not every surface has an RPC: `sync_pull_addons` DOES NOT EXIST
// on this server (PGRST202), and the addon list is only obtained by reading the `addons` table directly, as
// the web app does on the happy path.
char *nuvem_tabela(const char *tabela, const char *consulta,
                   const char *bearer, int *status);

// Update only enabled on an existing addon row; never insert or replace a list.
char *nuvem_addon_alternar(const char *consulta, int ativo, const char *bearer, unsigned prazo_ms, int *status);

// Casa (2026-12-12): writes ONE row of `addons` (POST with no query, PATCH or DELETE with the filter).
char *nuvem_addon_linha(const char *metodo, const char *consulta, const char *body, const char *bearer,
                        unsigned prazo_ms, int *status);

// Escapes a value to go into a URL query. Without this, an id with "+" or "&" would break the filter silently,
// and the read would fall back to the whole table or to empty: neither looks like an error.
void nuvem_url_escapar(const char *valor, char *dst, unsigned tam);

// 1 when the error answer indicates that the FUNCTION or the TABLE does not exist on this server
// (PGRST202/PGRST205). The web uses this to fall back to a legacy table; here it serves to say "this surface
// does not exist" instead of retrying forever.
int nuvem_erro_ausente(const char *corpoErro);

// Shared brake. A network failure takes down ALL the surfaces together for a while: without this, a server
// that is down turns into twelve parallel retry loops, each consuming the same CPU time the drawing needs.
void nuvem_falhou(void);
void nuvem_ok(void);
int  nuvem_freio_ativo(void);

#endif
