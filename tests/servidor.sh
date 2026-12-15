#!/bin/bash
# Servidor proprio (self-host): descoberta, troca e isolamento da sessao contra um
# servidor FALSO local. Ver o cabecalho de tests/servidor.c. Sem rede externa.
set -eu
cd "$(dirname "$0")/.."
dir="$(mktemp -d "${TMPDIR:-/tmp}/nuvio-servidor.XXXXXX")"
srv=""
trap '[ -n "$srv" ] && kill "$srv" 2>/dev/null; rm -rf "$dir"' EXIT
cat > "$dir/falso.py" <<'PY'
import http.server, json, sys
log_arq, porta_arq = sys.argv[1], sys.argv[2]
class H(http.server.BaseHTTPRequestHandler):
    def log_message(self, *a): pass
    def manda(self, st, corpo, tipo="application/json", extra=None):
        b = corpo.encode()
        self.send_response(st)
        self.send_header("Content-Type", tipo)
        self.send_header("Content-Length", str(len(b)))
        for k, v in (extra or {}).items(): self.send_header(k, v)
        self.end_headers(); self.wfile.write(b)
    def base(self): return "http://%s" % self.headers.get("Host")
    def doc(self, **kw):
        d = {"version": 1, "service": "nuvio", "self_hosted": True,
             "backend_url": self.base() + "/api/", "publishable_key": "sb_publishable_teste",
             "capabilities": {"email_password_auth": True, "tv_login": True}}
        d.update(kw)
        return self.manda(200, json.dumps(d))
    def do_GET(self):
        p = self.path
        if p == "/valido/.well-known/nuvio": return self.doc()
        if p == "/jwt/.well-known/nuvio": return self.doc(publishable_key="eyJhbGciOi.anon.x")
        if p == "/semqr/.well-known/nuvio":
            return self.doc(publishable_key="sb_publishable_semqr", capabilities={"email_password_auth": True})
        if p == "/soqr/.well-known/nuvio":
            return self.doc(publishable_key="sb_publishable_soqr", capabilities={"tv_login": True})
        if p == "/semcap/.well-known/nuvio": return self.doc(capabilities={})
        if p == "/versao2/.well-known/nuvio": return self.doc(version=2)
        if p == "/naoproprio/.well-known/nuvio": return self.doc(self_hosted=False)
        if p == "/grande/.well-known/nuvio":
            return self.doc(extra="x" * (70 * 1024))
        if p == "/redir/.well-known/nuvio":
            return self.manda(302, "", "text/plain", {"Location": "/valido/.well-known/nuvio"})
        if p == "/quebrado/.well-known/nuvio":
            return self.manda(200, "<html>painel</html>", "text/html")
        if p == "/erro500/.well-known/nuvio":
            return self.manda(500, "{}")
        return self.manda(404, "{}")
    def do_POST(self):
        n = int(self.headers.get("Content-Length") or 0)
        self.rfile.read(n)
        with open(log_arq, "a") as f:
            f.write(json.dumps({"path": self.path, "apikey": self.headers.get("apikey"),
                                "auth": self.headers.get("Authorization")}) + "\n")
        return self.manda(200, "{}")
s = http.server.ThreadingHTTPServer(("127.0.0.1", 0), H)
open(porta_arq, "w").write(str(s.server_address[1]))
s.serve_forever()
PY
: > "$dir/pedidos"
python3 "$dir/falso.py" "$dir/pedidos" "$dir/porta" & srv=$!
for i in $(seq 50); do [ -s "$dir/porta" ] && break; sleep 0.1; done
porta=$(cat "$dir/porta")
base="http://127.0.0.1:$porta"
flags=(-O1 -g -Isrc -Itests -I/opt/homebrew/include -I/opt/homebrew/include/SDL2 -pthread -Wall -Wextra
       -Wno-deprecated-declarations -Wno-macro-redefined
       "-DNV_SUPABASE_URL=\"http://localhost:$porta/cloud\"" "-DNV_SUPABASE_ANON_KEY=\"anon-padrao\""
       "-DNV_TV_LOGIN_BASE=\"https://app.example.com/tv-login\"")
if [ "${SANITIZE:-0}" = 1 ]; then flags+=(-fsanitize=address,undefined -fno-omit-frame-pointer); fi
bin="$dir/teste"
cc "${flags[@]}" src/servidor.c src/sessao.c src/nuvem.c src/rede.c src/redeurl.c src/js.c src/jsw.c \
   tests/servidor.c tests/sessao_boundary_stub.c -o "$bin"
d="$dir/dados"; mkdir -p "$d"
NV_T_DIR="$d" NV_T_BASE="$base" NV_T_LOG="$dir/pedidos" "$bin" > "$dir/saida" 2>&1 || { cat "$dir/saida"; echo "servidor.sh: FALHOU"; exit 1; }
cat "$dir/saida"
NV_T_DIR="$d" NV_T_BASE="$base" NV_T_LOG="$dir/pedidos" "$bin" recarregar > "$dir/saida2" 2>&1 || { cat "$dir/saida2"; echo "servidor.sh: FALHOU (recarregar)"; exit 1; }
cat "$dir/saida2"
# NUNCA no log: chave publica inteira e token.
if grep -E 'sb_publishable_teste|refresh-falso|eyJzdWIi' "$dir/saida" "$dir/saida2"; then
  echo "servidor.sh: segredo no log"; exit 1; fi
echo "servidor.sh: ok"
