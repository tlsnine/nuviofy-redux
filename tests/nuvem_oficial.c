// THE OFFICIAL SERVER IS BUILT IN (nuvem.c): a build with no -DNV_SUPABASE_* values (no
// local.properties) opens on api.nuvio.tv with the public publishable key and the nuvio.tv QR page,
// and a build that brings its own values keeps them. tests/nuvem_oficial.sh builds it both ways.
#include "nuvem.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

char *dados_ler(const char *nome) { (void)nome; return NULL; }
int dados_gravar(const char *nome, const char *conteudo) { (void)nome; (void)conteudo; return 1; }
int dados_apagar(const char *nome) { (void)nome; return 1; }
void dados_uuid(char *dst, unsigned tam) { snprintf(dst, tam, "00000000-0000-4000-8000-000000000000"); }
const char *i18n(const char *s) { return s; }

int main(int argc, char **argv) {
  int proprio = argc > 1 && !strcmp(argv[1], "proprio"), ok;
  nuvem_configurar(NULL);
  if (proprio)
    ok = nuvem_pronta() && !strcmp(nuvem_url(), "https://outro.example.com") && !strcmp(nuvem_anon(), "chave-do-build");
  else
    ok = nuvem_pronta() && nuvem_padrao_pronto() && !strcmp(nuvem_url(), "https://api.nuvio.tv") &&
         !strncmp(nuvem_anon(), "sb_publishable_", 15) && !strcmp(nuvem_base_login(), "https://nuvio.tv/tv-login");
  printf("  %-60s %s\n", proprio ? "valores do build vencem" : "sem valores: servidor oficial embutido",
         ok ? "ok" : "FALHOU");
  return ok ? 0 : 1;
}
