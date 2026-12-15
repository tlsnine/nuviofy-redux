#include "addonsui.h"
#include "ilha.h"
#include "fontefalha.h"
#include <string.h>
#include <assert.h>
#include <stdio.h>
static int total, logada, ocupado, pedidos, avisos, trocas, flags[128], saveFail, reapplied;
const char *addons_base(int i) { static char b[64]; snprintf(b,sizeof b,"addon-%d",i); return b; }
void fontefalha_addon_chave(const char *b,char *k,unsigned n) { snprintf(k,n,"%s",b); }
int fontefalha_addon_ao_vivo(const char *k) { int i; assert(sscanf(k,"addon-%d",&i)==1); return flags[i]; }
int fontefalha_addon_definir_ao_vivo(const char *k,int on) {
  int i; assert(sscanf(k,"addon-%d",&i)==1); if(saveFail) return 0; flags[i]=on; return 1;
}
void stream_filtro_atualizar(void) { reapplied++; }

int addons_n(void) { return total; }
void addons_sondar_manifestos(void) {}
void addons_alternar(int i) { assert(i >= 0 && i < total); trocas++; }
void sync_sujar_addons(const char *u) { (void)u; }
int addons_ativo(int i) { (void)i; return 1; }
const char *addons_nome(int i) { (void)i; return "x"; }
static int editados, abertos, aberto;
int sync_editar_addon(const char *de, const char *para, const char *nome) {
  (void)nome; editados++; assert(de && !para); total--; return 1;
}
void teclado_contexto(const char *k) { (void)k; }
void teclado_abrir_com(const char *t, const char *d, int m, const char *a, const char *v) {
  (void)t; (void)d; (void)m; (void)a; (void)v; abertos++;
}
int teclado_aberto(void) { return aberto; }
void teclado_evento(const SDL_Event *e) { (void)e; }
void teclado_atualizar(float dt, Uint32 a) { (void)dt; (void)a; }
int teclado_resultado(void) { return 0; }
const char *teclado_texto(void) { return ""; }
int sessao_logada(void) { return logada; }
int  sessao_local(void)           { return 0; }   // local-only mode (sessao.h): off here
int sync_manual_addons_rodando(void) { return ocupado; }
int sync_manual_addons(void) { pedidos++; ocupado = 1; return 1; }
const char *i18n(const char *s) { return s; }
void ilha_avisar(const char *k, int t, const char *i, const char *s, unsigned ms, int tecla) {
  (void)k; (void)t; (void)i; (void)s; (void)ms; (void)tecla; avisos++;
}
static void tecla(SDL_Keycode k) {
  SDL_Event e = {0}; e.type = SDL_KEYDOWN; e.key.keysym.sym = k; addonsui_evento(&e);
}
int main(void) {
  // Row 0 adds (needs the account), then the addons, sync and live TV.
  addonsui_abrir(); tecla(SDLK_RETURN); assert(!abertos);
  tecla(SDLK_DOWN); tecla(SDLK_RETURN); assert(avisos == 1 && !pedidos);
  logada = 1; tecla(SDLK_RETURN); tecla(SDLK_RETURN); assert(pedidos == 1);
  tecla(SDLK_UP); tecla(SDLK_RETURN); assert(abertos == 1);
  for (int n = 2; n <= 128; n += 126) {
    total = n; ocupado = 0; addonsui_abrir(); assert(addonsui_foco() == 1);
    { int t = trocas, e = editados, a = abertos;
      tecla(SDLK_RETURN); assert(trocas == t && addonsui_foco() == 0);      // opens its page
      tecla(SDLK_RETURN); assert(trocas == t + 1);
      tecla(SDLK_DOWN); tecla(SDLK_RETURN); assert(abertos == a + 1);
      tecla(SDLK_DOWN); tecla(SDLK_RETURN); assert(editados == e);          // only arms
      tecla(SDLK_UP); tecla(SDLK_DOWN); tecla(SDLK_RETURN); assert(editados == e);
      tecla(SDLK_RETURN); assert(editados == e + 1 && addonsui_foco() == 1);
      total = n; }
    addonsui_ponteiro(n + 1, 0); assert(addonsui_foco() == n + 1);
    tecla(SDLK_KP_ENTER); assert(pedidos == (n == 2 ? 2 : 3));
    addonsui_abrir();
    for (int i = 0; i < n + 5; i++) tecla(SDLK_DOWN);
    assert(addonsui_foco() == n + 2);
    tecla(SDLK_UP); assert(addonsui_foco() == n + 1);
    tecla(SDLK_DOWN); tecla(SDLK_RETURN);
    assert(addonsui_ao_vivo() && addonsui_foco() == 0);
    int old = trocas, oldPedidos = pedidos;
    addonsui_ponteiro(n-1,0); tecla(SDLK_RETURN);
    assert(flags[n-1] && reapplied > 0 && trocas == old && pedidos == oldPedidos);
    saveFail = 1; tecla(SDLK_RETURN); assert(flags[n-1]); saveFail = 0;
    tecla(SDLK_RETURN); assert(!flags[n-1]);
    tecla(SDLK_DOWN); assert(addonsui_foco() == n-1);
    tecla(SDLK_ESCAPE); assert(!addonsui_ao_vivo() && addonsui_foco() == n+2);
    addonsui_abrir(); assert(!addonsui_ao_vivo());
  }
  puts("addons_sync_ui: ok (empty list, 128 addons, remote, pointer, busy)");
}
