#!/bin/bash
# Modo local ("Usar sem conta") e os addons guardados nesta TV. Ver o cabecalho de
# tests/modolocal.c. Sem rede.
set -eu
cd "$(dirname "$0")/.."
dir="$(mktemp -d "${TMPDIR:-/tmp}/nuvio-modolocal.XXXXXX")"
trap 'rm -rf "$dir"' EXIT
flags=(-O1 -g -Isrc -Itests -I/opt/homebrew/include -I/opt/homebrew/include/SDL2 -pthread -Wall -Wextra
       -Wno-deprecated-declarations -Wno-macro-redefined
       "-DNV_SUPABASE_URL=\"http://127.0.0.1:9/cloud\"" "-DNV_SUPABASE_ANON_KEY=\"anon-padrao\""
       "-DNV_TV_LOGIN_BASE=\"https://app.example.com/tv-login\"")
if [ "${SANITIZE:-0}" = 1 ]; then flags+=(-fsanitize=address,undefined -fno-omit-frame-pointer); fi
bin="$dir/teste"
cc "${flags[@]}" src/sessao.c src/addonslocal.c src/nuvem.c src/rede.c src/redeurl.c src/js.c src/jsw.c \
   tests/modolocal.c tests/sessao_boundary_stub.c -o "$bin"
d="$dir/dados"; mkdir -p "$d"
for etapa in "" reabrir conta; do
  NV_T_DIR="$d" "$bin" $etapa > "$dir/saida" 2>&1 || { cat "$dir/saida"; echo "modolocal.sh: FALHOU ($etapa)"; exit 1; }
  cat "$dir/saida"
done
echo "modolocal.sh: ok"
