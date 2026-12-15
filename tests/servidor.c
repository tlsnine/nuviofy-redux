// CUSTOM (SELF-HOSTED) SERVER (servidor.c), end to end against a FAKE local server
// (tests/servidor.sh starts an http.server on 127.0.0.1; the build's "official" server is
// localhost:<same port>/cloud, a different host). It runs the REAL servidor.c, nuvem.c, sessao.c
// and rede.c: discovery and the requests that follow go out through the app's HTTP stack.
//
//   1. URL normalization (pure);
//   2. /.well-known/nuvio parsing (pure), NuvioTV's policy: version 1, service "nuvio",
//      self_hosted true, backend_url + publishable_key required, at least one capability;
//   3. trust-warning inputs (pure): https or not, public host or private network;
//   4. discovery over HTTP: ok, 404, 500, redirect, refused connection, non-JSON, too large,
//      wrong version, not self-hosted, no sign-in method, the official server's own address;
//   5. switching servers WIPES the session; re-applying the same endpoint keeps it; back to the
//      official server wipes again; the QR page is <backend>/tv-login; capabilities reach the login;
//   6. requests go to the new backend with its key; an sb_publishable_ key without a user token
//      sends no Bearer, a JWT-style key does;
//   7. (second process, argv "recarregar") servidor.json brings the server back on startup.
#include "servidor.h"
#include "sessao.h"
#include "nuvem.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "nvtmp.h"

static const char *pasta(void) { const char *d = getenv("NV_T_DIR"); return d && *d ? d : nvt_dir(); }
char *dados_ler(const char *nome) {
  char c[600]; FILE *f; long n; char *b;
  snprintf(c, sizeof c, "%s/%s", pasta(), nome);
  f = fopen(c, "rb"); if (!f) return NULL;
  fseek(f, 0, SEEK_END); n = ftell(f); fseek(f, 0, SEEK_SET);
  b = malloc((size_t)n + 1); n = (long)fread(b, 1, (size_t)n, f); b[n] = 0; fclose(f);
  return b;
}
int dados_gravar(const char *nome, const char *conteudo) {
  char c[600]; FILE *f;
  snprintf(c, sizeof c, "%s/%s", pasta(), nome);
  f = fopen(c, "wb"); if (!f) return 0; fputs(conteudo ? conteudo : "", f); fclose(f); return 1;
}
int dados_apagar(const char *nome) {
  char c[600]; snprintf(c, sizeof c, "%s/%s", pasta(), nome); return remove(c) == 0;
}
void dados_uuid(char *dst, unsigned tam) { snprintf(dst, tam, "00000000-0000-4000-8000-000000000000"); }
const char *i18n(const char *s) { return s; }

static int falhas;
static void confere(const char *d, int ok) {
  printf("  %-70s %s\n", d, ok ? "ok" : "FALHOU");
  if (!ok) falhas++;
}

static const char *base(void) { return getenv("NV_T_BASE"); }   // http://127.0.0.1:<porta>
static char *u(const char *caminho) {
  static char ring[8][300]; static int i;
  char *b = ring[i++ % 8];
  snprintf(b, 300, "%s%s", base(), caminho);
  return b;
}

#define JWT "x.eyJzdWIiOiJ1MSIsImV4cCI6NDEwMjQ0NDgwMH0.y"
static void logar(void) {
  dados_gravar("sessao.txt", JWT "\nrefresh-falso\n0\n");
  sessao_iniciar();
}
static int temArquivo(const char *nome) { char *b = dados_ler(nome); int r = b != NULL; free(b); return r; }

// Last request the fake server saw (one JSON line per request in $NV_T_LOG).
static void ultimoPedido(char *dst, size_t n) {
  char *b = NULL, *l;
  FILE *f = fopen(getenv("NV_T_LOG"), "rb");
  long t;
  dst[0] = 0;
  if (!f) return;
  fseek(f, 0, SEEK_END); t = ftell(f); fseek(f, 0, SEEK_SET);
  b = malloc((size_t)t + 1); t = (long)fread(b, 1, (size_t)t, f); b[t] = 0; fclose(f);
  while (t > 0 && (b[t - 1] == '\n')) b[--t] = 0;
  l = strrchr(b, '\n');
  snprintf(dst, n, "%s", l ? l + 1 : b);
  free(b);
}

static char *oficial(void) {   // http://localhost:<port>/cloud (the build's server)
  static char b[300];
  const char *p = strstr(base(), "127.0.0.1");
  snprintf(b, sizeof b, "http://localhost%s/cloud", p ? p + 9 : "");
  return b;
}

static void normalizacao(void) {
  char o[SRV_URL_MAX], e[SRV_ERRO_MAX];
  printf("-- normalizacao\n");
  confere("https implicito, espacos e barras",
          servidor_normalizar_url("  hub.example.com///  ", o, sizeof o, e, sizeof e) && !strcmp(o, "https://hub.example.com"));
  confere("http explicito com porta",
          servidor_normalizar_url("http://192.168.1.50:8289/", o, sizeof o, e, sizeof e) && !strcmp(o, "http://192.168.1.50:8289"));
  confere("esquema em maiusculas vira minusculo",
          servidor_normalizar_url("HTTPS://Hub.Example.com/", o, sizeof o, e, sizeof e) && !strcmp(o, "https://Hub.Example.com"));
  confere("subcaminho preservado",
          servidor_normalizar_url("https://ex.com/nuvio/", o, sizeof o, e, sizeof e) && !strcmp(o, "https://ex.com/nuvio"));
  confere("o proprio /.well-known/nuvio colado sai",
          servidor_normalizar_url("https://ex.com/.well-known/nuvio", o, sizeof o, e, sizeof e) && !strcmp(o, "https://ex.com"));
  confere("ftp:// recusado", !servidor_normalizar_url("ftp://hub.example.com", o, sizeof o, e, sizeof e) && e[0]);
  confere("vazio recusado", !servidor_normalizar_url("   ", o, sizeof o, e, sizeof e) && e[0]);
  confere("sem host recusado", !servidor_normalizar_url("https:///x", o, sizeof o, e, sizeof e));
  confere("usuario:senha@ recusado", !servidor_normalizar_url("https://eu:segredo@hub.example.com", o, sizeof o, e, sizeof e));
  confere("@ no caminho aceito", servidor_normalizar_url("https://hub.example.com/@x", o, sizeof o, e, sizeof e));
  confere("espaco no meio recusado", !servidor_normalizar_url("hub example.com", o, sizeof o, e, sizeof e));
  confere("query recusada", !servidor_normalizar_url("hub.example.com?x=1", o, sizeof o, e, sizeof e));
  confere("quebra de linha recusada", !servidor_normalizar_url("hub.example.com\r\nX: y", o, sizeof o, e, sizeof e));
}

#define DOC(extra) "{\"version\":1,\"service\":\"nuvio\",\"self_hosted\":true," \
  "\"backend_url\":\"https://backend.example.com/\",\"publishable_key\":\"sb_publishable_abc\"," extra "}"
#define CAPS_AMBAS "\"capabilities\":{\"email_password_auth\":true,\"tv_login\":true}"

static void leitura(void) {
  ServidorDesc d;
  char e[SRV_ERRO_MAX];
  printf("-- leitura do documento de descoberta\n");
  confere("documento do self-host",
          servidor_ler_descoberta(DOC(CAPS_AMBAS), &d, e, sizeof e) &&
          !strcmp(d.backend, "https://backend.example.com") && !strcmp(d.chave, "sb_publishable_abc") &&
          d.qr == 1 && d.email == 1);
  confere("so e-mail: QR desligado",
          servidor_ler_descoberta(DOC("\"capabilities\":{\"email_password_auth\":true}"), &d, e, sizeof e) &&
          d.qr == 0 && d.email == 1);
  confere("so QR: e-mail desligado",
          servidor_ler_descoberta(DOC("\"capabilities\":{\"tv_login\": true,\"email_password_auth\":false}"), &d, e, sizeof e) &&
          d.qr == 1 && d.email == 0);
  confere("nenhum modo de entrar recusado",
          !servidor_ler_descoberta(DOC("\"capabilities\":{}"), &d, e, sizeof e) && strstr(e, "modo de entrar"));
  confere("sem capabilities nem features: QR e e-mail",
          servidor_ler_descoberta("{\"version\":1,\"service\":\"nuvio\",\"self_hosted\":true,"
                                  "\"backend_url\":\"https://b.example.com\",\"publishable_key\":\"k\"}",
                                  &d, e, sizeof e) && d.qr && d.email);
  // The hub/fork shape: no service/self_hosted, anon_key + publishable_key, features.
  confere("formato de hub: anon_key + features, barra no fim tirada",
          servidor_ler_descoberta("{\"version\":1,\"name\":\"Unitas Hub\",\"backend_url\":\"https://x.supabase.co/\","
                                  "\"anon_key\":\"sb_publishable_abc\",\"publishable_key\":\"sb_publishable_abc\","
                                  "\"features\":{\"auth\":true,\"sync\":true,\"addons\":true}}", &d, e, sizeof e) &&
          !strcmp(d.backend, "https://x.supabase.co") && !strcmp(d.chave, "sb_publishable_abc") && d.qr && d.email);
  confere("formato de hub minimo: so backend_url e anon_key",
          servidor_ler_descoberta("{\"backend_url\":\"https://h.example.com\",\"anon_key\":\"eyJ.a.b\"}",
                                  &d, e, sizeof e) && !strcmp(d.chave, "eyJ.a.b") && d.qr && d.email);
  confere("features.auth false: nenhum modo de entrar",
          !servidor_ler_descoberta("{\"backend_url\":\"https://h.example.com\",\"anon_key\":\"k\","
                                   "\"features\":{\"auth\":false}}", &d, e, sizeof e) && strstr(e, "modo de entrar"));
  confere("sem chave nenhuma: documento invalido",
          !servidor_ler_descoberta("{\"backend_url\":\"https://h.example.com\"}", &d, e, sizeof e) &&
          strstr(e, "inválido"));
  confere("service de outro programa recusado",
          !servidor_ler_descoberta("{\"service\":\"outro\",\"backend_url\":\"https://h.example.com\","
                                   "\"anon_key\":\"k\"}", &d, e, sizeof e) && e[0]);
  confere("versao 2 recusada",
          !servidor_ler_descoberta("{\"version\":2,\"service\":\"nuvio\",\"self_hosted\":true,"
                                   "\"backend_url\":\"https://b.example.com\",\"publishable_key\":\"k\"," CAPS_AMBAS "}",
                                   &d, e, sizeof e) && strstr(e, "versão"));
  confere("service diferente recusado",
          !servidor_ler_descoberta("{\"version\":1,\"service\":\"outro\",\"self_hosted\":true,"
                                   "\"backend_url\":\"https://b.example.com\",\"publishable_key\":\"k\"," CAPS_AMBAS "}",
                                   &d, e, sizeof e) && strstr(e, "não é deste app"));
  confere("service NUVIO em maiusculas aceito",
          servidor_ler_descoberta("{\"version\":1,\"service\":\"NUVIO\",\"self_hosted\":true,"
                                  "\"backend_url\":\"https://b.example.com\",\"publishable_key\":\"k\"," CAPS_AMBAS "}",
                                  &d, e, sizeof e));
  confere("self_hosted false recusado",
          !servidor_ler_descoberta("{\"version\":1,\"service\":\"nuvio\",\"self_hosted\":false,"
                                   "\"backend_url\":\"https://b.example.com\",\"publishable_key\":\"k\"," CAPS_AMBAS "}",
                                   &d, e, sizeof e) && strstr(e, "servidor próprio"));
  confere("so anon_key (sem publishable_key): aceita",
          servidor_ler_descoberta("{\"version\":1,\"service\":\"nuvio\",\"self_hosted\":true,"
                                  "\"backend_url\":\"https://b.example.com\",\"anon_key\":\"eyJ.a.b\"," CAPS_AMBAS "}",
                                  &d, e, sizeof e) && !strcmp(d.chave, "eyJ.a.b"));
  confere("chave vazia recusada",
          !servidor_ler_descoberta("{\"version\":1,\"service\":\"nuvio\",\"self_hosted\":true,"
                                   "\"backend_url\":\"https://b.example.com\",\"publishable_key\":\"\"," CAPS_AMBAS "}",
                                   &d, e, sizeof e) && strstr(e, "chave pública"));
  confere("JSON quebrado recusado", !servidor_ler_descoberta("<html>oi</html>", &d, e, sizeof e) && e[0]);
  confere("chave com quebra de linha recusada (injecao de cabecalho)",
          !servidor_ler_descoberta("{\"version\":1,\"service\":\"nuvio\",\"self_hosted\":true,"
                                   "\"backend_url\":\"https://b.example.com\",\"publishable_key\":\"k\\r\\nX: y\"," CAPS_AMBAS "}",
                                   &d, e, sizeof e) && !d.chave[0]);
  confere("backend_url com esquema invalido recusado",
          !servidor_ler_descoberta("{\"version\":1,\"service\":\"nuvio\",\"self_hosted\":true,"
                                   "\"backend_url\":\"file:///etc\",\"publishable_key\":\"k\"," CAPS_AMBAS "}",
                                   &d, e, sizeof e) && strstr(e, "backend"));
  confere("backend_url com usuario:senha recusado",
          !servidor_ler_descoberta("{\"version\":1,\"service\":\"nuvio\",\"self_hosted\":true,"
                                   "\"backend_url\":\"https://a:b@b.example.com\",\"publishable_key\":\"k\"," CAPS_AMBAS "}",
                                   &d, e, sizeof e));
}

static void confianca(void) {
  printf("-- aviso de confianca\n");
  confere("https e seguro", servidor_url_segura("https://b.example.com") && !servidor_url_segura("http://b.example.com"));
  confere("dominio publico", servidor_host_publico("https://nuvio.example.com"));
  confere("IP publico", servidor_host_publico("http://8.8.8.8:8080"));
  confere("192.168 privado", !servidor_host_publico("http://192.168.1.50:8289"));
  confere("10/8 privado", !servidor_host_publico("http://10.0.0.2"));
  confere("172.16-31 privado, 172.32 publico",
          !servidor_host_publico("http://172.20.1.1") && servidor_host_publico("http://172.32.1.1"));
  confere("169.254 privado", !servidor_host_publico("http://169.254.10.10"));
  confere("localhost e .local privados",
          !servidor_host_publico("http://localhost:3000") && !servidor_host_publico("https://nas.local"));
  confere("loopback privado", !servidor_host_publico("http://127.0.0.1:9000"));
  confere("servidor oficial reconhecido (mesmo host e porta)", servidor_e_oficial(oficial()));
  confere("outro host nao e o oficial", !servidor_e_oficial(base()));
}

static void descoberta(void) {
  ServidorDesc d;
  char h[SRV_URL_MAX], e[SRV_ERRO_MAX], esperado[300];
  int i;
  printf("-- descoberta por HTTP\n");
  snprintf(esperado, sizeof esperado, "%s/api", base());
  confere("ok: backend e chave do documento",
          servidor_descobrir_agora(u("/valido/"), h, sizeof h, &d, e, sizeof e) &&
          !strcmp(h, u("/valido")) && !strcmp(d.backend, esperado) && !strcmp(d.chave, "sb_publishable_teste"));
  confere("endereco com /.well-known/nuvio colado",
          servidor_descobrir_agora(u("/valido/.well-known/nuvio"), h, sizeof h, &d, e, sizeof e) &&
          !strcmp(h, u("/valido")));
  confere("404 com o codigo na mensagem",
          !servidor_descobrir_agora(u("/naoexiste"), h, sizeof h, &d, e, sizeof e) && strstr(e, "HTTP 404"));
  confere("HTTP 500 com o codigo na mensagem",
          !servidor_descobrir_agora(u("/erro500"), h, sizeof h, &d, e, sizeof e) && strstr(e, "HTTP 500"));
  confere("redirecionamento seguido",
          servidor_descobrir_agora(u("/redir"), h, sizeof h, &d, e, sizeof e) && !strcmp(d.backend, esperado));
  confere("corpo que nao e JSON",
          !servidor_descobrir_agora(u("/quebrado"), h, sizeof h, &d, e, sizeof e) && strstr(e, "inválido"));
  confere("documento maior que 64 KB",
          !servidor_descobrir_agora(u("/grande"), h, sizeof h, &d, e, sizeof e) && strstr(e, "maior"));
  confere("versao 2", !servidor_descobrir_agora(u("/versao2"), h, sizeof h, &d, e, sizeof e) && strstr(e, "versão"));
  confere("nao e servidor proprio",
          !servidor_descobrir_agora(u("/naoproprio"), h, sizeof h, &d, e, sizeof e) && strstr(e, "servidor próprio"));
  confere("sem modo de entrar",
          !servidor_descobrir_agora(u("/semcap"), h, sizeof h, &d, e, sizeof e) && strstr(e, "modo de entrar"));
  confere("conexao recusada",
          !servidor_descobrir_agora("http://127.0.0.1:9", h, sizeof h, &d, e, sizeof e) && strstr(e, "acessar"));
  confere("o endereco do servidor oficial e recusado (ja selecionado)",
          !servidor_descobrir_agora(oficial(), h, sizeof h, &d, e, sizeof e) && strstr(e, "já está selecionado"));
  // The async path the login screen uses.
  confere("assincrona: comeca", servidor_descobrir(u("/valido"), e, sizeof e));
  for (i = 0; i < 2000 && servidor_descoberta_estado() == SRV_DESC_BUSCANDO; i++) usleep(2000);
  confere("assincrona: resultado ok", servidor_descoberta_pegar(h, sizeof h, &d, e, sizeof e) &&
          !strcmp(d.chave, "sb_publishable_teste") && servidor_descoberta_estado() == SRV_DESC_PARADO);
  confere("assincrona: erro chega como erro", servidor_descobrir(u("/versao2"), e, sizeof e));
  for (i = 0; i < 2000 && servidor_descoberta_estado() == SRV_DESC_BUSCANDO; i++) usleep(2000);
  confere("assincrona: mensagem do erro", !servidor_descoberta_pegar(h, sizeof h, &d, e, sizeof e) && strstr(e, "versão"));
  confere("assincrona: cancelada descarta a resposta", servidor_descobrir(u("/valido"), e, sizeof e));
  servidor_descoberta_cancelar();
  usleep(300000);
  confere("assincrona: nada a pegar depois de cancelar",
          servidor_descoberta_estado() == SRV_DESC_PARADO && !servidor_descoberta_pegar(h, sizeof h, &d, e, sizeof e));
}

static void troca(void) {
  ServidorDesc d;
  char h[SRV_URL_MAX], e[SRV_ERRO_MAX], ped[2000], esperado[300];
  int st = 0;
  char *r;
  printf("-- troca de servidor\n");
  servidor_ao_trocar(sessao_sair);
  logar();
  confere("logado no servidor oficial", sessao_logada() && !servidor_proprio());
  confere("oficial: QR e e-mail", servidor_tem_qr() && servidor_tem_email());
  confere("descobre o proprio", servidor_descobrir_agora(u("/valido"), h, sizeof h, &d, e, sizeof e));
  confere("aplica o proprio", servidor_aplicar_proprio(h, &d, e, sizeof e));
  confere("a troca apagou a sessao (memoria e disco)", !sessao_logada() && !temArquivo("sessao.txt"));
  snprintf(esperado, sizeof esperado, "%s/api", base());
  confere("nuvem aponta para o backend novo", !strcmp(nuvem_url(), esperado) && nuvem_modo_proprio());
  snprintf(esperado, sizeof esperado, "%s/api/tv-login", base());
  confere("pagina do QR = backend + /tv-login", !strcmp(nuvem_base_login(), esperado) && servidor_tem_qr());
  confere("servidor.json gravado", temArquivo("servidor.json"));
  confere("endereco digitado guardado para a proxima troca", !strcmp(servidor_endereco(), u("/valido")));
  { char host[120]; servidor_host(host, sizeof host);
    confere("host para exibir", !strncmp(host, "127.0.0.1:", 10)); }
  confere("com um proprio ativo, o oficial manda usar o item do menu",
          !servidor_descobrir_agora(oficial(), h, sizeof h, &d, e, sizeof e) && strstr(e, "Usar o servidor oficial"));
  servidor_descobrir_agora(u("/valido"), h, sizeof h, &d, e, sizeof e);

  r = nuvem_rpc_com("teste", "{}", NULL, &st);
  free(r);
  ultimoPedido(ped, sizeof ped);
  confere("pedido foi ao backend novo", st == 200 && strstr(ped, "\"/api/rest/v1/rpc/teste\""));
  confere("apikey = chave publicavel, sem Bearer",
          strstr(ped, "\"apikey\": \"sb_publishable_teste\"") && strstr(ped, "\"auth\": null"));
  r = nuvem_rpc_com("teste", "{}", "tok-usuario", &st);
  free(r);
  ultimoPedido(ped, sizeof ped);
  confere("com token de usuario, Bearer do usuario", strstr(ped, "\"auth\": \"Bearer tok-usuario\"") != NULL);

  logar();
  confere("reaplicar o MESMO servidor mantem a sessao",
          servidor_aplicar_proprio(h, &d, e, sizeof e) && sessao_logada() && temArquivo("sessao.txt"));

  confere("servidor com chave estilo JWT", servidor_descobrir_agora(u("/jwt"), h, sizeof h, &d, e, sizeof e) &&
          servidor_aplicar_proprio(h, &d, e, sizeof e));
  confere("chave mudou: sessao apagada", !sessao_logada() && !temArquivo("sessao.txt"));
  r = nuvem_rpc_com("teste", "{}", NULL, &st);
  free(r);
  ultimoPedido(ped, sizeof ped);
  confere("chave JWT vai tambem como Bearer", strstr(ped, "\"auth\": \"Bearer eyJhbGciOi.anon.x\"") != NULL);

  confere("so e-mail", servidor_descobrir_agora(u("/semqr"), h, sizeof h, &d, e, sizeof e) &&
          servidor_aplicar_proprio(h, &d, e, sizeof e) && !servidor_tem_qr() && servidor_tem_email() &&
          !nuvem_base_login()[0]);
  confere("so QR", servidor_descobrir_agora(u("/soqr"), h, sizeof h, &d, e, sizeof e) &&
          servidor_aplicar_proprio(h, &d, e, sizeof e) && servidor_tem_qr() && !servidor_tem_email());
  { ServidorDesc ruim = d;
    ruim.qr = ruim.email = 0;
    confere("aplicar sem modo de entrar recusado", !servidor_aplicar_proprio(h, &ruim, e, sizeof e) && e[0]);
    ruim = d;
    snprintf(ruim.chave, sizeof ruim.chave, "com espaco");
    confere("aplicar com chave invalida recusado", !servidor_aplicar_proprio(h, &ruim, e, sizeof e) && e[0]); }

  logar();
  confere("volta ao oficial apaga a sessao", servidor_aplicar_nuvem() && !sessao_logada() && !temArquivo("sessao.txt"));
  confere("oficial restaurado", !nuvem_modo_proprio() && !strcmp(nuvem_url(), oficial()) && !servidor_proprio() &&
          servidor_tem_qr() && servidor_tem_email() && !servidor_endereco()[0]);
  confere("oficial: sem servidor.json", !temArquivo("servidor.json"));
  logar();
  confere("oficial de novo: sessao mantida", !servidor_aplicar_nuvem() && sessao_logada());

  // Leaves a custom server saved for the second process.
  confere("deixa o proprio gravado", servidor_descobrir_agora(u("/valido"), h, sizeof h, &d, e, sizeof e) &&
          servidor_aplicar_proprio(h, &d, e, sizeof e));
  logar();
}

static void recarregar(void) {
  char esperado[300];
  printf("-- recarregar (novo processo)\n");
  confere("antes de carregar: oficial", !strcmp(nuvem_url(), oficial()));
  servidor_ao_trocar(sessao_sair);
  servidor_carregar();
  sessao_iniciar();
  snprintf(esperado, sizeof esperado, "%s/api", base());
  confere("servidor proprio restaurado do disco", servidor_proprio() && !strcmp(nuvem_url(), esperado) &&
          !strcmp(nuvem_anon(), "sb_publishable_teste") && servidor_tem_qr() && servidor_tem_email());
  snprintf(esperado, sizeof esperado, "%s/api/tv-login", base());
  confere("pagina do QR restaurada", !strcmp(nuvem_base_login(), esperado));
  confere("sessao do proprio restaurada junto", sessao_logada());
  // Signed in: the private server stays. Without the account (what login_iniciar checks), forgotten.
  sessao_sair();
  servidor_esquecer();
  confere("sem conta: de volta ao oficial, servidor.json apagado",
          !servidor_proprio() && !strcmp(nuvem_url(), oficial()) && !temArquivo("servidor.json"));
  confere("e o QR volta a ser o oficial", !strcmp(nuvem_base_login(), "https://app.example.com/tv-login"));
  // Put back what the rest of this section expects.
  dados_gravar("sessao.txt", JWT "\nrefresh-falso\n0\n");
  // A corrupt file never becomes a server, and the session next to it does not survive.
  dados_gravar("servidor.json", "{\"server_mode\":\"self_hosted\",\"backend_url\":\"\"}");
  nuvem_definir(NULL, NULL, NULL);
  servidor_carregar();
  confere("arquivo incompleto: oficial e sem sessao", !nuvem_modo_proprio() && !sessao_logada() &&
          !temArquivo("sessao.txt") && !temArquivo("servidor.json"));
}

int main(int argc, char **argv) {
  setvbuf(stdout, NULL, _IOLBF, 0);
  nuvem_configurar(NULL);
  if (argc > 1 && !strcmp(argv[1], "recarregar")) recarregar();
  else { normalizacao(); leitura(); confianca(); descoberta(); troca(); }
  if (falhas) { printf("servidor: %d FALHA(S)\n", falhas); return 1; }
  return 0;
}
