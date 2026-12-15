// LOCAL-ONLY MODE ("Usar sem conta", sessao.h) and its addons (addonslocal.h), with the REAL
// sessao.c and addonslocal.c. tests/modolocal.sh runs it three times on the same data folder:
//   (default)  fresh install: no account, no local mode; choosing it saves it; the addons added
//              in it round-trip through addons-locais.txt (on/off, names with tabs);
//   reabrir    a new process comes back in local mode; leaving it erases the flag only;
//   conta      a saved account plus a leftover flag: the account wins and the flag goes away.
#include "sessao.h"
#include "addons.h"
#include "addonslocal.h"
#include "nuvem.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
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

// The addon list (addons.c) in memory: what addonslocal reads and writes.
static AddonRemoto lista[ADDONS_MAX];
static int nLista, definicoes;
int addons_exportar(AddonRemoto *saida, int max) {
  int n = nLista < max ? nLista : max;
  memcpy(saida, lista, (size_t)n * sizeof *lista);
  return n;
}
int addons_definir_lista(const AddonRemoto *l, int n) {
  definicoes++;
  nLista = n;
  memcpy(lista, l, (size_t)n * sizeof *l);
  return 1;
}

static int falhas;
static void confere(const char *d, int ok) {
  printf("  %-70s %s\n", d, ok ? "ok" : "FALHOU");
  if (!ok) falhas++;
}
static int temArquivo(const char *nome) {
  char *t = dados_ler(nome);
  free(t);
  return t != NULL;
}
static void addon(int i, const char *nome, const char *url, int ativo) {
  memset(&lista[i], 0, sizeof lista[i]);
  snprintf(lista[i].nome, sizeof lista[i].nome, "%s", nome);
  snprintf(lista[i].url, sizeof lista[i].url, "%s", url);
  lista[i].ativo = ativo;
}

static void novo(void) {
  char *t;
  printf("-- instalacao nova\n");
  sessao_iniciar();
  confere("sem conta e sem modo local", !sessao_logada() && !sessao_local() && !sessao_dentro());

  // Nothing saved yet: the package list stays.
  nLista = 0; definicoes = 0;
  addonslocal_carregar();
  confere("sem arquivo: a lista do pacote fica", definicoes == 0);

  sessao_entrar_local();
  confere("usar sem conta: modo local, nao e sessao", sessao_local() && sessao_dentro() && !sessao_logada());
  confere("modo local gravado no disco", temArquivo("modo-local.txt"));

  addon(0, "Cinemeta", "https://v3-cinemeta.strem.io/manifest.json", 1);
  addon(1, "Meu\taddon", "https://addon.example.com/abc/manifest.json", 0);
  nLista = 2;
  confere("grava a lista local", addonslocal_gravar());
  t = dados_ler("addons-locais.txt");
  confere("formato: liga, nome sem tab, url",
          t && !strcmp(t, "1\tCinemeta\thttps://v3-cinemeta.strem.io/manifest.json\n"
                          "0\tMeu addon\thttps://addon.example.com/abc/manifest.json\n"));
  free(t);

  nLista = 0; definicoes = 0;
  addonslocal_carregar();
  confere("relida: dois addons, uma definicao", definicoes == 1 && nLista == 2);
  confere("relida: ligado/desligado e nomes", lista[0].ativo && !lista[1].ativo &&
          !strcmp(lista[0].nome, "Cinemeta") && !strcmp(lista[1].nome, "Meu addon"));
  confere("relida: urls inteiras", !strcmp(lista[1].url, "https://addon.example.com/abc/manifest.json"));

  // A broken line is skipped, not the whole file.
  dados_gravar("addons-locais.txt", "lixo sem tabs\n1\tA\thttps://a.example.com/manifest.json\r\n1\tB\t\n");
  nLista = 0; definicoes = 0;
  addonslocal_carregar();
  confere("linhas quebradas ignoradas, CRLF aceito",
          nLista == 1 && !strcmp(lista[0].url, "https://a.example.com/manifest.json"));
  addon(0, "Cinemeta", "https://v3-cinemeta.strem.io/manifest.json", 1);
  nLista = 1;
  addonslocal_gravar();
}

static void reabrir(void) {
  printf("-- reabrir (novo processo)\n");
  sessao_iniciar();
  confere("volta em modo local", sessao_local() && sessao_dentro() && !sessao_logada());
  nLista = 0; definicoes = 0;
  addonslocal_carregar();
  confere("addons locais voltam", nLista == 1 && !strcmp(lista[0].nome, "Cinemeta"));
  sessao_sair_local();
  confere("entrar em uma conta: sai do modo local", !sessao_local() && !sessao_dentro());
  confere("so a marca sai; os addons ficam", !temArquivo("modo-local.txt") && temArquivo("addons-locais.txt"));
}

#define JWT "x.eyJzdWIiOiJ1MSIsImV4cCI6NDEwMjQ0NDgwMH0.y"
static void conta(void) {
  printf("-- conta gravada + marca local\n");
  dados_gravar("modo-local.txt", "1\n");
  dados_gravar("sessao.txt", JWT "\nrefresh-falso\n0\n");
  sessao_iniciar();
  confere("a conta vale", sessao_logada() && sessao_dentro());
  confere("a marca local some", !sessao_local() && !temArquivo("modo-local.txt"));
}

int main(int argc, char **argv) {
  setvbuf(stdout, NULL, _IOLBF, 0);
  nuvem_configurar(NULL);
  if (argc > 1 && !strcmp(argv[1], "reabrir")) reabrir();
  else if (argc > 1 && !strcmp(argv[1], "conta")) conta();
  else novo();
  if (falhas) { printf("modolocal: %d FALHA(S)\n", falhas); return 1; }
  return 0;
}
