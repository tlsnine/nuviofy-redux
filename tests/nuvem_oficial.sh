#!/bin/bash
# O servidor oficial embutido em nuvem.c. Ver tests/nuvem_oficial.c. Sem rede.
set -euo pipefail
cd "$(dirname "$0")/.."
dir="$(mktemp -d "${TMPDIR:-/tmp}/nuvio-nuvemof.XXXXXX")"
trap 'rm -rf "$dir"' EXIT
flags=(-O1 -g -Isrc -Itests -I/opt/homebrew/include -I/opt/homebrew/include/SDL2 -pthread -Wall -Wextra
       -Wno-deprecated-declarations -Wno-macro-redefined)
fontes=(src/nuvem.c src/rede.c src/redeurl.c src/js.c src/jsw.c tests/nuvem_oficial.c tests/sessao_boundary_stub.c)
cc "${flags[@]}" "${fontes[@]}" -o "$dir/oficial"
cc "${flags[@]}" "-DNV_SUPABASE_URL=\"https://outro.example.com\"" "-DNV_SUPABASE_ANON_KEY=\"chave-do-build\"" \
   "${fontes[@]}" -o "$dir/proprio"
"$dir/oficial" | grep -v '^\[nuvem\]'
"$dir/proprio" proprio | grep -v '^\[nuvem\]'
echo "nuvem_oficial.sh: ok"
