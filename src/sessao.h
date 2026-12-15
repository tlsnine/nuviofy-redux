// The account: tokens on disk, TV login by code, renewal and sign-out.
//
// This is the module that swaps the owner's secret files (art/trakt.txt,
// art/addons.txt) for a real session. Until it exists, the .ipk cannot be
// distributed: it delivers the Trakt token and the debrid keys of whoever built it.
//
// FLOW, read from js/core/auth/qrLoginService.js. It is not the web's email and
// password login, and not by preference: the busca.c keyboard only has "a-z0-9",
// no capitals, no "@" and no dot. An email cannot be typed in this app today.
//   1. ANONYMOUS session (POST /auth/v1/signup; if refused, /auth/v1/token?
//      grant_type=anonymous). Without it the server answers 401 to the two RPCs
//      that follow.
//   2. start_tv_login_session -> returns a CODE.
//   3. the person opens the URL on the phone and types the code.
//   4. poll_tv_login_session until authorized.
//   5. /functions/v1/tv-logins-exchange -> access_token + refresh_token.
//
// Step 1 is the most surprising: it looks like login starts from scratch, but the
// TV already has to be authenticated as SOMEONE to ask for a code.
#ifndef NV_SESSAO_H
#define NV_SESSAO_H

#include <stddef.h>

typedef enum {
  SES_DESLOGADO = 0,
  SES_PEDINDO,      // buscando codigo
  SES_AGUARDANDO,   // code on screen, waiting for the person to authorize
  SES_TROCANDO,     // autorizado, trocando pelo token
  SES_LOGADO,
  SES_ERRO,
  SES_EMAIL         // login por e-mail e senha em andamento (#216)
} SesEstado;

// Loads the saved session, if any. Call after dados_iniciar and nuvem_configurar.
void sessao_iniciar(void);

SesEstado   sessao_estado(void);
int         sessao_logada(void);          // 1 only with a USER session
const char *sessao_codigo(void);          // codigo a exibir; "" fora do fluxo
const char *sessao_url_login(void);       // URL a exibir
const char *sessao_erro(void);            // last failure, so the screen can show it
const char *sessao_usuario(void);         // `sub` of the JWT; "" when signed out

// RAW ACCESS TOKEN, for whoever needs to authenticate to a server that is NOT the
// Nuvio Supabase. Today only the recommendations service (recomenda.c), which sends
// `Authorization: Bearer <this>` and asks Supabase itself whose it is, so it needs
// the token and not the `sub`.
//
// Returns "" when there is no USER session: an anonymous session (see step 1 of the
// flow above) has a token and no owner, and sending that token to another server
// would create a new "person" on every start. The caller must never write the value
// to disk or to the log.
//
// COPY, not pointer (#203): the token is rewritten by the renewal on another thread
// (sync, contapend, visto...), and whoever read the internal buffer while it was being
// swapped could send a half JWT. Copies the token to dst (n bytes, 3000 is enough)
// under the session lock; returns 1 when there is a USER token, 0 (and dst = "") when
// there is none. The old sessao_token() was removed on purpose: there is no way to
// return a pointer to a buffer that another thread rewrites.
int sessao_token_copiar(char *dst, size_t n);
// Local immutable identity for queued actions. Never refreshes or performs HTTP.
int sessao_identidade_local_copiar(char *usuario, size_t nUsuario, char *jwt, size_t nJwt);
// An expired token (or one within 60 s of expiring) does NOT leave: the copy renews
// first, once, through the same single renewal as the 401. Renewal failing (server
// down, no refresh token, refused) = 0 and dst = "": nothing goes to the Worker.
// The Worker refused the token `tok` we sent with a 401: it renews ONCE, if it is still
// the session's token. Whoever already swapped the token does not renew again.
void sessao_token_recusado(const char *tok);

// Starts the login flow on its own thread (the calls block). Idempotent while a flow
// is in progress.
void sessao_login_comecar(void);

// Runs one step of the flow. Call once per frame; does not block. This is where the
// poll is rescheduled: there is no hidden timer inside the module.
void sessao_passo(unsigned agoraMs);

void sessao_cancelar(void);

// 1 while a login request is in flight (code, poll, exchange, e-mail). The self-hosted server
// switch waits for it: a thread finishing after the swap would store a token of the OLD server.
// Cleared by sessao_passo on the main loop.
int  sessao_ocupada(void);

// EMAIL AND PASSWORD LOGIN (#216), the same as the web app (authManager.js
// signInWithEmail): POST /auth/v1/token?grant_type=password with the anonymous key.
// The session is saved EXACTLY like the QR one (sessao.txt). Interrupts the QR flow.
// Does not block: the result shows up in sessao_estado() (LOGADO) or in
// sessao_erro_email() when it goes back to DESLOGADO. Email, password and token NEVER
// go to the log; the internal copies are erased right after the request.
void sessao_login_email(const char *email, const char *senha);
// Last email login failure, already translated; "" when there is no failure.
const char *sessao_erro_email(void);

// Pure, for tests/sessao_email.c: the screen text for an error response from
// /auth/v1/token (status + body). Writes to dst.
void sessao_email_erro_de(int status, const char *corpo, char *dst, unsigned tam);

// Erases the tokens from disk and memory. After this the app has no account at all,
// which is what the user expects from "sign out".
void sessao_sair(void);

// LOCAL-ONLY MODE: the person chose "Usar sem conta" on the login screen. The app opens on the
// home with what is kept on this TV (addons added here, history, the list) and talks to no
// account server. It is NOT a session: sessao_logada() stays 0, so sync, profiles from the
// account and everything else that needs one stays off. Saved on disk so the choice survives a
// restart; a real sign-in and "Entrar em uma conta" in Settings clear it.
int  sessao_local(void);
void sessao_entrar_local(void);
void sessao_sair_local(void);
// Someone is using the app: signed in, or in local-only mode. For what the SCREENS show (the
// home instead of the login, the island, the reminders), never for what talks to an account.
int  sessao_dentro(void);

// AUTHENTICATED RPC as the user. Returns the body (freed by the caller) or NULL.
// On a 401 it renews the token and repeats ONCE; if the renewal is REFUSED (4xx), the
// session falls back to SES_DESLOGADO instead of sitting in a limbo where the app
// looks logged in and nothing syncs. BLOCKS: call it from a sync thread, never from the
// drawing loop. Safe with several threads at once (#203): the renewal is single. Whoever
// gets a 401 with a token that another thread already swapped only repeats with the new
// one, and whoever arrives during a renewal waits for its result.
char *sessao_rpc(const char *funcao, const char *corpoJson, int *status);

// Mesma coisa para /functions/v1/<nome>.
char *sessao_funcao(const char *nome, const char *corpoJson, int *status);

// Table READ as the user. It exists because not every surface has an RPC: the addon
// list only comes from the `addons` table, and reading it with the anonymous key
// returns 401 "permission denied for table addons". RLS needs the token of whoever is
// asking to know which rows are theirs.
char *sessao_tabela(const char *tabela, const char *consulta, int *status);

#endif
