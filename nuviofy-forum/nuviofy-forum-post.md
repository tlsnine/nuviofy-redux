# Nuviofy: self-hosted server support, built-in official server, and local-only mode

**Branch:** `feature/self-hosted-server` (`c5e3300`) vs `main` (`a8d4563`, v2.1.4)
**Diff:** 75 files changed, 3,942 insertions(+), 87 deletions(-)
**Compare:** https://github.com/tlsnine/nuviofy-redux/compare/main...feature/self-hosted-server

## What changed

- **Official server built in and always the default.** A build with no `local.properties` / no
  `NUVIO_SUPABASE_*` and `TV_LOGIN_WEB_BASE_URL` values now opens on the official Nuvio sign-in
  (`https://api.nuvio.tv`, public publishable key, `https://nuvio.tv/tv-login`). A build that
  supplies its own values still wins; `-DNV_SEM_OFICIAL` disables the fallback for tests.
- **Self-hosted server option via a `⋮` menu on the login screen.** The address is typed by hand
  (never pre-filled, never remembered after sign-out), discovery is `GET <url>/.well-known/nuvio`,
  then a trust review dialog before switching. Switching servers **wipes the whole account first**
  (session, Trakt, Simkl, Floppy, WeTrakr, home rows, pinned lists, sync caches), so a token from
  one server is never sent to another.
- **Local-only mode:** a "Usar sem conta" / "Use without an account" button below the e-mail
  sign-in. Addons added on the TV are saved locally in `addons-locais.txt` and never uploaded.
- **Publishable keys (`sb_publishable_…`) are not JWTs**, so they go in `apikey` only; `Bearer`
  is reserved for a user token. Legacy JWT anon keys keep going in both headers.
- **Android:** network security config (cleartext allowed for LAN servers, user CAs in debug
  builds only) and a URL keyboard type for the server-address field.
- **30 translation tables** updated for the new strings, plus dedicated tests and a design doc
  (`SELF_HOSTED_SERVER.md`).

## Diffstat by group

| Group | Files | Insertions | Deletions |
|---|---:|---:|---:|
| Core source + Android + tooling | 27 | 1,629 | 82 |
| Translations (`src/idioma_*.h`, 30 files) | 30 | 1,230 | 0 |
| Tests | 17 | 826 | 5 |
| Docs (`SELF_HOSTED_SERVER.md`) | 1 | 257 | 0 |
| **Total** | **75** | **3,942** | **87** |

### Largest source changes

| File | +/- | Purpose |
|---|---:|---|
| `src/servidor.c` | +567 / -0 | Server model, URL validation, discovery parser, trust rules, async discovery, switch/forget |
| `src/loginservidor.c` | +415 / -0 | `⋮` button, server menu, URL field, trust review and official-server dialogs |
| `src/login.c` | +129 / -28 | Restored official sign-in look, `⋮` menu wiring, "Usar sem conta" button |
| `src/nuvem.c` | +95 / -15 | Built-in official server, runtime endpoint swap under mutex, publishable-key headers |
| `src/servidor.h` | +96 / -0 | Public contract and design rules for the server module |
| `src/addonslocal.c` | +69 / -0 | Local-only addon list (`addons-locais.txt`) |
| `src/ajustes.c` | +40 / -20 | Extracted `ajustes_esquecer_conta()` used by sign-out and server switch |
| `src/loginservidor.h` | +39 / -0 | Login server-menu interface |
| `src/sessao.c` | +34 / -4 | Local-only session mode (`modo-local.txt`) |
| `src/app.c` | +22 / -6 | Opens home in local-only mode; uses `sessao_dentro()` instead of `sessao_logada()` |
| `android/.../network_security_config.xml` | +17 / -0 | Cleartext LAN + system CAs + debug-only user CAs |

## Key diff excerpts

### Built-in official server and runtime endpoint swap (`src/nuvem.c`)

```diff
+#define NV_OFICIAL_URL      "https://api.nuvio.tv"
+#define NV_OFICIAL_CHAVE    "sb_publishable_1Clq8rlTVACkdcZuqr6_AD__xUUC_EN"
+#define NV_OFICIAL_TV_LOGIN "https://nuvio.tv/tv-login"
...
+  // Address and key go together: an official key never goes to another project's URL.
+  if (!url[0] && !anon[0]) {
+    snprintf(url, sizeof url, "%s", NV_OFICIAL_URL);
+    snprintf(anon, sizeof anon, "%s", NV_OFICIAL_CHAVE);
+    if (!baseLogin[0]) snprintf(baseLogin, sizeof baseLogin, "%s", NV_OFICIAL_TV_LOGIN);
+  }
...
+// Supabase's new publishable keys (sb_publishable_...) are NOT JWTs: the gateway reads
+// them from `apikey` alone, and sending one as a Bearer is refused as an invalid JWT.
+int nuvem_chave_publicavel(const char *chave) {
+  return chave && !strncmp(chave, "sb_publishable_", 15);
+}
+static void cabAutorizacao(char *dst, size_t n, const char *bearer, const char *chave) {
+  if (bearer && *bearer) snprintf(dst, n, "Authorization: Bearer %s", bearer);
+  else if (!nuvem_chave_publicavel(chave)) snprintf(dst, n, "Authorization: Bearer %s", chave);
+  else dst[0] = 0;
+}
```

### Discovery and isolation contract (`src/servidor.h`)

```diff
+// DISCOVERY (same policy as NuvioTV's ServerDiscoveryPolicy). The person types the Backend URL
+// their server administrator gave them; the app reads GET <url>/.well-known/nuvio:
+//   {"version":1,"service":"nuvio","self_hosted":true,"backend_url":"https://...",
+//    "publishable_key":"...","capabilities":{"email_password_auth":true,"tv_login":true}}
+//
+// ISOLATION. Changing the endpoint wipes the account FIRST (session, Trakt, addons, caches:
+// the hook given to servidor_ao_trocar) and only then points nuvem.c at the new server. A JWT
+// signed by one GoTrue never goes to another. Re-applying the SAME endpoint keeps the session.
+//
+// Persistence: servidor.json in dados_dir(), next to sessao.txt. No file = official server.
```

### Account wipe extracted for sign-out and server switch (`src/ajustes.c`)

```diff
+// EVERYTHING that belongs to the account on this TV: the "Sair da conta" row and the
+// self-hosted server switch (servidor.c, via servidor_ao_trocar) both wipe through here, so a
+// new server never inherits the previous one's session, Trakt, addons or home.
+void ajustes_esquecer_conta(void) {
+  sessao_sair();
+  traktauth_esquecer();
+  simklauth_esquecer();
+  simkl_esquecer();
+  floppy_esquecer();
+  wetrakr_esquecer();
+  fil_esquecer();
+  lst_esquecer_conta();
+  sync_esquecer_usuario();
+}
```

### Local-only mode (`src/sessao.c`)

```diff
+#define ARQ_LOCAL  "modo-local.txt"
+static int modoLocal;
...
+int sessao_local(void) { return modoLocal; }
+int sessao_dentro(void) { return modoLocal || sessao_logada(); }
+void sessao_entrar_local(void) {
+  sessao_cancelar();   // the QR poll stops asking the server
+  modoLocal = 1;
+  dados_gravar(ARQ_LOCAL, "1\n");
+  dados_sincronizar_logo();
+}
+void sessao_sair_local(void) {
+  if (!modoLocal) return;
+  ...
+}
```

### Login screen: `⋮` menu and "Usar sem conta" button (`src/login.c`)

```diff
+  // THE SIGN-IN SCREEN ALWAYS STARTS ON THE OFFICIAL SERVER: a private server lives only while its
+  // account is signed in. Getting here without one (app start, "Sair da conta", a session lost)
+  // forgets it; whoever wants it again types the address in the ⋮ menu.
+  if (servidor_proprio() && !sessao_logada()) servidor_esquecer();
+  lsrv_iniciar();
+  if (!temQr() && temEmail()) { abrirEmail(); return; }
...
+  pilula(NV_TELA_W * 0.5f, y, LG_EMAIL_PILL_W, "Usar sem conta",
+         animFoco[LE_LOCAL], 1.0f, ptFocoEmail, LE_LOCAL);
```

### Local addons in local-only mode (`src/addonslocal.h`)

```diff
+// ADDONS OF LOCAL-ONLY MODE (sessao.h, "Usar sem conta"). With an account the list comes from
+// the account (sync.c); without one there is nowhere to fetch it from, so the addons the person
+// adds on this TV are kept here, in addons-locais.txt (dados.h), one per line:
+//   <1|0 enabled>\t<name>\t<manifest URL>
+// They belong to this TV only and are never sent anywhere.
```

### Android network security config (new file)

```diff
+<?xml version="1.0" encoding="utf-8"?>
+<!-- Same behaviour as usesCleartextTraffic="true" (self-hosted servers on the LAN often use
+     plain http://), plus user-installed CAs in debug builds only, for testing a self-hosted
+     server behind a private CA. Release builds trust the system store alone. -->
+<network-security-config>
+    <base-config cleartextTrafficPermitted="true">
+        <trust-anchors>
+            <certificates src="system" />
+        </trust-anchors>
+    </base-config>
+    <debug-overrides>
+        <trust-anchors>
+            <certificates src="system" />
+            <certificates src="user" />
+        </trust-anchors>
+    </debug-overrides>
+</network-security-config>
```

## Tests added

| Test | Files | Covers |
|---|---|---|
| `tests/servidor.sh` + `tests/servidor.c` | 446 lines | Discovery, trust, switch, isolation, reload against a local fake server |
| `tests/modolocal.sh` + `tests/modolocal.c` | 162 lines | Local-only mode across restarts, sign-in replacing it, local addon persistence |
| `tests/nuvem_oficial.sh` + `tests/nuvem_oficial.c` | 41 lines | Built-in official server vs. build-provided values |
| `tests/login_shot.sh` + `tests/login_shot.c` | 165 lines | Desktop screenshot of the sign-in screen |
| Existing tests stubbed | 9 files | Stubs / `-DNV_SEM_OFICIAL` for builds that must stay offline |

## Full diff

- Full unified diff: `git diff main..feature/self-hosted-server`
- Core diff without the 30 repetitive translation tables: `nuviofy-core.diff` (105 KB, 27 files)
- Full design notes and file-by-file walkthrough: `SELF_HOSTED_SERVER.md` in the branch
- GitHub compare view: https://github.com/tlsnine/nuviofy-redux/compare/main...feature/self-hosted-server
