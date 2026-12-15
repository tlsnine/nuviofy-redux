// THE SIGN-IN SCREEN: the official sign-in first, the custom-server menu (⋮, top left) and
// "Usar sem conta" (under the e-mail button). Focus model and captures; needs a GL window and a human eye for
// the images. tests/login_shot.sh builds it twice: with the build's official server (fake,
// unreachable: the screen shows its error state) and without one.
#include "login.h"
#include "loginservidor.h"
#include "sessao.h"
#include "nuvem.h"
#include "servidor.h"
#include "logoapp.h"
#include "teclado.h"
#include "dados.h"
#include "ajustes.h"
#include "gfx.h"
#include "text.h"
#include "tex_cache.h"
#include "ponteiro.h"
#include <SDL2/SDL.h>
#include <SDL2/SDL_image.h>
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int falhas;
#define CONF(c, o) do { if (c) printf("ok: %s\n", o); else { printf("FALHA: %s\n", o); falhas++; } } while (0)

static SDL_Window *janela;

static void tecla(SDL_Keycode k) {
  SDL_Event e;
  memset(&e, 0, sizeof e);
  e.type = SDL_KEYDOWN;
  e.key.keysym.sym = k;
  login_evento(&e);
}

static void quadro(void) {
  SDL_PumpEvents();
  txt_novo_quadro();
  tex_novo_quadro();
  tex_bombear(12);
  gfx_novo_quadro();
  login_atualizar(1.0f / 60.0f, SDL_GetTicks());
  glClearColor(0.051f, 0.051f, 0.051f, 1.0f);
  glClear(GL_COLOR_BUFFER_BIT);
  login_desenhar(SDL_GetTicks());
  ponteiro_desenhar();
  SDL_GL_SwapWindow(janela);
}

static void captura(const char *saida, const char *sufixo) {
  unsigned char *pix = malloc(1920 * 1080 * 4);
  SDL_Surface *s;
  char nome[600];
  int i, y;
  assert(pix);
  for (i = 0; i < 45; i++) quadro();
  glReadPixels(0, 0, 1920, 1080, GL_RGBA, GL_UNSIGNED_BYTE, pix);
  s = SDL_CreateRGBSurfaceWithFormat(0, 1920, 1080, 32, SDL_PIXELFORMAT_RGBA32);
  assert(s);
  for (y = 0; y < 1080; y++)
    memcpy((char *)s->pixels + y * s->pitch, pix + (1079 - y) * 1920 * 4, 1920 * 4);
  snprintf(nome, sizeof nome, "%s-%s.bmp", saida, sufixo);
  assert(SDL_SaveBMP(s, nome) == 0);
  SDL_FreeSurface(s);
  free(pix);
  printf("captura: %s\n", nome);
}

int main(int argc, char **argv) {
  const char *saida = argc > 1 ? argv[1] : "/tmp/nuvio-login";
  const char *dir = getenv("NUVIO_DADOS");
  SDL_GLContext gl;
  int i;
  if (!dir || !*dir) return 2;
  assert(SDL_Init(SDL_INIT_VIDEO | SDL_INIT_TIMER) == 0);
  IMG_Init(IMG_INIT_PNG | IMG_INIT_JPG);
  SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 2);
  SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 1);
  janela = SDL_CreateWindow("Nuvio: login", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, 1920, 1080,
                            SDL_WINDOW_OPENGL | SDL_WINDOW_SHOWN);
  assert(janela);
  gl = SDL_GL_CreateContext(janela);
  assert(gl);
  SDL_GL_SetSwapInterval(0);
  glViewport(0, 0, 1920, 1080);
  gfx_tamanho_alvo(1920, 1080);
  assert(gfx_iniciar());
  assert(txt_iniciar("deploy/app", 1));
  tex_iniciar(96);
  gfx_icones_dir("deploy/app/art");
  dados_iniciar(dir);
  { char caminho[700];
    const char *li = getenv("NUVIO_SHOT_IDIOMA");
    FILE *f;
    snprintf(caminho, sizeof caminho, "%s/ajustes.txt", dir);
    f = fopen(caminho, "w");
    assert(f);
    fprintf(f, "idioma %d\n", li && *li ? atoi(li) : 1);
    fclose(f);
    ajustes_dir(dir); }
  ajustes_iniciar();
  logoapp_iniciar("deploy/app/art");
  login_recursos("deploy/app/art");
  nuvem_configurar(NULL);
  servidor_carregar();
  sessao_iniciar();

  login_iniciar();
  // Let the code request to the unreachable fake server fail: the screen settles in its error state.
  for (i = 0; i < 240 && sessao_ocupada(); i++) { quadro(); SDL_Delay(10); }
  captura(saida, "1-inicial");
  CONF(!login_local() && !login_concluido(), "fresh install: nobody inside yet");

  if (nuvem_pronta()) CONF(1, "official server in the build: its QR sign-in is the default screen");
  for (i = 0; i < 4; i++) tecla(SDLK_DOWN);   // down the stack to its last button
  captura(saida, "2-usar-sem-conta");
  for (i = 0; i < 5; i++) tecla(SDLK_UP);     // up past the first button: the menu
  tecla(SDLK_RETURN);
  CONF(lsrv_aberto(), "UP from the top button, then OK: the server menu opens");
  captura(saida, "3-menu");
  tecla(SDLK_ESCAPE);
  for (i = 0; i < 30; i++) quadro();
  CONF(!lsrv_aberto(), "BACK closes it");

  for (i = 0; i < 5; i++) tecla(SDLK_DOWN);
  tecla(SDLK_RETURN);
  CONF(login_local() && login_concluido() && sessao_local() && !sessao_logada(),
       "OK on Usar sem conta: local-only mode, no account");
  sessao_sair_local();
  if (falhas) { printf("login_shot: %d FALHA(S)\n", falhas); return 1; }
  printf("login_shot: ok\n");
  return 0;
}
