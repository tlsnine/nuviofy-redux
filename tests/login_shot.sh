#!/bin/bash
# A tela de entrada: o login oficial por padrao, o menu do servidor proprio (⋮) e
# "Usar sem conta". Nao entra na suite: precisa de janela GL e de olho humano.
# Monta duas vezes: com servidor oficial (falso, inalcancavel) e sem servidor.
#   bash tests/login_shot.sh /tmp/nuvio-login
set -eu
export TMPDIR="${TMPDIR:-/tmp}"
cd "$(dirname "$0")/.."
tmp="$(mktemp -d "${TMPDIR%/}/nuvio-login-shot-XXXXXX")"
trap 'rm -rf "$tmp"' EXIT
sources=()
for source in src/*.c src/dts/*.c; do
  [ "$source" = "src/main.c" ] && continue
  sources+=("$source")
done
saida="${1:-${TMPDIR%/}/nuvio-login}"
for variante in oficial semservidor; do
  defs=(-DNV_TRAKT_CLIENT_ID='"chave-de-teste"' -DAJUSTES_TESTE)
  if [ "$variante" = oficial ]; then
    defs+=(-DNV_SUPABASE_URL='"http://127.0.0.1:9"' -DNV_SUPABASE_ANON_KEY='"anon-teste"'
           -DNV_TV_LOGIN_BASE='"https://app.example.com/tv-login"')
  fi
  cc "${sources[@]}" tests/login_shot.c -Isrc -o "$tmp/shot-$variante" "${defs[@]}" -O1 -g \
    -I/opt/homebrew/include -I/opt/homebrew/include/SDL2 -L/opt/homebrew/lib \
    -lSDL2 -lSDL2_image -lSDL2_ttf -lz -framework OpenGL \
    -Wno-deprecated-declarations -Wno-macro-redefined
  dados="$(mktemp -d "$tmp/dados-XXXXXX")"
  echo "-- $variante"
  NUVIO_DADOS="$dados" "$tmp/shot-$variante" "$saida-$variante"
done
