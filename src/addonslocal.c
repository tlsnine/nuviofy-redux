#include "addonslocal.h"
#include "addons.h"
#include "dados.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define ARQ_ADDONS_LOCAIS "addons-locais.txt"

// 128 addons of ~2 KB each: on the heap, not on the drawing thread's stack.
static AddonRemoto *lista(void) {
  static AddonRemoto *l;
  if (!l) l = calloc(ADDONS_MAX, sizeof *l);
  return l;
}

// A tab or a line break in a name would break the line format: they become spaces.
static void limparNome(char *s) {
  for (; *s; s++) if (*s == '\t' || *s == '\n' || *s == '\r') *s = ' ';
}

void addonslocal_carregar(void) {
  AddonRemoto *l = lista();
  char *t = dados_ler(ARQ_ADDONS_LOCAIS), *p, *fim;
  int n = 0;
  if (!t || !l) { free(t); return; }
  for (p = t; *p && n < ADDONS_MAX; p = fim) {
    char *c1, *c2;
    fim = strchr(p, '\n');
    if (fim) *fim++ = 0; else fim = p + strlen(p);
    c1 = strchr(p, '\t');
    c2 = c1 ? strchr(c1 + 1, '\t') : NULL;
    if (!c1 || !c2) continue;
    *c1 = *c2 = 0;
    if (c2[1] == 0) continue;
    memset(&l[n], 0, sizeof l[n]);
    l[n].ativo = p[0] == '1';
    snprintf(l[n].nome, sizeof l[n].nome, "%s", c1 + 1);
    snprintf(l[n].url, sizeof l[n].url, "%s", c2 + 1);
    { size_t u = strlen(l[n].url);
      if (u && l[n].url[u - 1] == '\r') l[n].url[u - 1] = 0; }
    if (l[n].url[0]) n++;
  }
  free(t);
  if (n) addons_definir_lista(l, n);
  printf("[addons] lista local: %d addon(s)\n", n);
}

int addonslocal_gravar(void) {
  AddonRemoto *l = lista();
  int n, i, ok;
  size_t tam = 0, usado = 0;
  char *buf;
  if (!l) return 0;
  n = addons_exportar(l, ADDONS_MAX);
  for (i = 0; i < n; i++) tam += strlen(l[i].nome) + strlen(l[i].url) + 8;
  buf = malloc(tam + 1);
  if (!buf) return 0;
  buf[0] = 0;
  for (i = 0; i < n; i++) {
    limparNome(l[i].nome);
    usado += (size_t)snprintf(buf + usado, tam + 1 - usado, "%d\t%s\t%s\n",
                              l[i].ativo ? 1 : 0, l[i].nome, l[i].url);
  }
  ok = dados_gravar(ARQ_ADDONS_LOCAIS, buf);
  free(buf);
  dados_sincronizar_logo();
  return ok;
}
