// Which account server the app talks to: the OFFICIAL Nuvio server (the build values, nuvem.c)
// or a CUSTOM self-hosted one (github.com/NuvioMedia/self-host). The official server is the
// default and the login screen looks exactly like it always did; a custom server is an option
// tucked in the server menu (the "⋮" button at the top left of the login, loginservidor.h), the
// same place and the same flow as the official NuvioTV client (ServerConnectionDialogs.kt).
//
// DISCOVERY (same policy as NuvioTV's ServerDiscoveryPolicy). The person types the Backend URL
// their server administrator gave them; the app reads GET <url>/.well-known/nuvio:
//   {"version":1,"service":"nuvio","self_hosted":true,"backend_url":"https://...",
//    "publishable_key":"...","capabilities":{"email_password_auth":true,"tv_login":true}}
// version must be 1, service "nuvio", self_hosted true; backend_url and publishable_key are
// required; at least one sign-in capability must be on (both default to OFF). The QR approval
// page is <backend_url>/tv-login. The official server's own address is refused (it is the
// "Use official server" item, not a custom one). The document is capped at 64 KB and a redirect
// never downgrades https to http.
//
// ISOLATION. Changing the endpoint wipes the account FIRST (session, Trakt, addons, caches:
// the hook given to servidor_ao_trocar) and only then points nuvem.c at the new server. A JWT
// signed by one GoTrue never goes to another. Re-applying the SAME endpoint keeps the session.
//
// Persistence: servidor.json in dados_dir(), next to sessao.txt. No file = official server.
#ifndef NV_SERVIDOR_H
#define NV_SERVIDOR_H
#include <stddef.h>

#define SRV_URL_MAX   256
#define SRV_CHAVE_MAX 1100
#define SRV_ERRO_MAX  240
#define SRV_DOC_MAX   (64 * 1024)

typedef struct {
  char backend[SRV_URL_MAX];   // normalized, no trailing slash
  char chave[SRV_CHAVE_MAX];   // publishable_key
  int  qr;                     // capabilities.tv_login (absent = 0)
  int  email;                  // capabilities.email_password_auth (absent = 0)
} ServidorDesc;

// PURE. Trims, assumes https:// when there is no scheme (http:// only when typed), rejects other
// schemes, an empty host, user:password@, spaces/control characters, '?' and '#', drops a typed
// "/.well-known/nuvio" suffix and trailing slashes. 1 = ok; 0 = `erro` has the reason (already
// translated).
int servidor_normalizar_url(const char *bruto, char *dst, size_t tam, char *erro, size_t errTam);

// PURE. Reads the /.well-known/nuvio body with the policy above. 1 = ok.
int servidor_ler_descoberta(const char *json, ServidorDesc *d, char *erro, size_t errTam);

// 1 when the key can travel in a header: no space, no control character, no quote.
int servidor_chave_valida(const char *chave);

// PURE. 1 when `url` uses https.
int servidor_url_segura(const char *url);
// PURE. 0 for localhost, *.local, loopback, 10/8, 172.16/12, 192.168/16, 169.254/16; 1 otherwise
// (NuvioTV isPublicServerHost). Picks the trust warning on the review dialog.
int servidor_host_publico(const char *url);
// 1 when `url` has the same host and port as the official server (the build's backend).
int servidor_e_oficial(const char *url);

// Call once at startup, AFTER nuvem_configurar and BEFORE sessao_iniciar: applies the saved
// custom server, if any, without wiping anything (it is the same server as last time).
void servidor_carregar(void);

// What the account wipe is. Registered by main.c (ajustes_esquecer_conta); tests pass
// sessao_sair. NULL = nothing is wiped (never in the app).
void servidor_ao_trocar(void (*esquecer)(void));

int         servidor_proprio(void);          // 1 = custom server active
const char *servidor_endereco(void);         // the Backend URL the person typed; "" when official
void        servidor_host(char *dst, size_t tam);  // "backend.example.com" for display
void        servidor_host_oficial(char *dst, size_t tam);  // the official one, for messages
int         servidor_tem_qr(void);           // the active server offers QR (TV) login
int         servidor_tem_email(void);        // the active server offers e-mail login

// Back to the official server. 1 when the endpoint changed (and the account was wiped).
int servidor_aplicar_nuvem(void);
// Back to the official server WITHOUT the account wipe (servidor_ao_trocar): for when there is no
// account on the private server to protect. The sign-in screen always starts on the official server
// (login.c), so a private server lives only while its account is signed in; signing out forgets it.
void servidor_esquecer(void);
// Custom endpoint. `hub` = what the person typed (normalized); `d` = the discovery result.
// 1 = applied (the account was wiped if the endpoint changed). 0 = `erro`.
int servidor_aplicar_proprio(const char *hub, const ServidorDesc *d, char *erro, size_t errTam);

// DISCOVERY, on its own thread (the request blocks up to 10 s; the drawing loop never waits).
enum { SRV_DESC_PARADO = 0, SRV_DESC_BUSCANDO, SRV_DESC_OK, SRV_DESC_ERRO };
// Starts it. 0 = the address is invalid (`erro`) or a discovery is already running.
int  servidor_descobrir(const char *bruto, char *erro, size_t errTam);
int  servidor_descoberta_estado(void);
// Takes the finished result (OK or ERRO) and returns to PARADO. 1 when OK.
int  servidor_descoberta_pegar(char *hub, size_t tamHub, ServidorDesc *d, char *erro, size_t errTam);
// Forgets the request in flight: its answer is discarded when it arrives.
void servidor_descoberta_cancelar(void);
// The same request, synchronous. For tests and for the thread itself.
int  servidor_descobrir_agora(const char *bruto, char *hub, size_t tamHub, ServidorDesc *d,
                              char *erro, size_t errTam);

#endif
