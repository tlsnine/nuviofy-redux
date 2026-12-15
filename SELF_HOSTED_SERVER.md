# Self-hosted server support, official sign-in and local-only mode

This document describes what was changed in Nuviofy to support a **self-hosted Nuvio backend**
([NuvioMedia/self-host](https://github.com/NuvioMedia/self-host)) while keeping the **official Nuvio
sign-in** as the default. It also adds a **local-only mode** that needs no account. It covers the
design rules, every file that changed, how to build and test, and how to check it on a device.

> Status: implemented, and every sign-in and setup flow tested by hand on an onn 4K Pro (Android TV,
> armeabi-v7a).

---

## Contents

1. [Goal](#1-goal)
2. [Design rules](#2-design-rules)
3. [How the design changed](#3-how-the-design-changed)
4. [Architecture](#4-architecture)
5. [File-by-file changes](#5-file-by-file-changes)
6. [Discovery protocol (`/.well-known/nuvio`)](#6-discovery-protocol-well-knownnuvio)
7. [Translations](#7-translations)
8. [Building](#8-building)
9. [Tests](#9-tests)
10. [Checking it on a device](#10-checking-it-on-a-device)
11. [Known issues and follow-ups](#11-known-issues-and-follow-ups)

---

## 1. Goal

The source was a local planning document, reference notes on the self-host protocol, and the official
[NuvioTV](https://github.com/NuvioMedia) client source (none of them are in this repository). The
requirements as they ended up:

| # | Requirement |
|---|-------------|
| 1 | A new install opens on the **official Nuvio sign-in**, which looks the same as the official client: the QR code first, then "Sign in with email and password". |
| 2 | A **⋮ menu in the top-left corner**, as in the official NuvioTV client, is the only way to reach a private server. |
| 3 | The private server address is **typed by hand each time**. Nothing is pre-filled, no servers are listed, and the address is forgotten after sign-out. |
| 4 | The private server's settings come from **`GET <address>/.well-known/nuvio`**. |
| 5 | Switching servers **erases the whole account first**, so a token from one server is never sent to another. |
| 6 | A **"Use without an account"** button on the main sign-in screen, below "Sign in with email and password". |
| 7 | Android network configuration (plain-http LAN servers, user CAs in debug builds), unit tests, and no new compiler warnings. |

## 2. Design rules

These rules are fixed (the user's words: *"the default server should always be the official nuvio
server address. Always!"*):

- **The official server is always the default.** Every time the sign-in screen opens with no
  signed-in account (app start, sign-out, expired session), any private server is forgotten.
- **A private server lasts only as long as its signed-in account.** After sign-out, the address has
  to be typed again.
- **The ⋮ menu lists no servers.** "Connect to custom server" opens with an empty field.
- **The sign-in screen keeps the official look.** The QR code was made smaller to fit the extra
  button; the ⋮ button sits to the left of the logo.

## 3. How the design changed

The work went through four rounds. The user rejected or corrected each of the first three:

1. **Server pill and chooser sheet** (from the first plan), plus a server row in Settings.
   *Rejected:* the private server should be an option of the official sign-in, not a replacement for it.
2. **⋮ menu modeled on NuvioTV's `ServerConnectionDialogs.kt`.** It worked against a private hub.
   *Feedback:* new installs must see the official sign-in, and the user wanted a local-only option.
3. **Official sign-in restored, plus "Use without an account".** *Feedback:* it must look like the
   official screen (a screenshot of the official client), and the local-only button must be on the main page.
4. **Official server built in and always the default** (final). A private server lives only in the
   ⋮ menu and is never pre-filled or remembered.

## 4. Architecture

```
main.c
  nuvem_configurar()           build values / art/nuvem.txt / built-in official server
  servidor_ao_trocar(ajustes_esquecer_conta)
  servidor_carregar()          re-applies a saved private server (only while its session exists)
  sessao_iniciar()             reads sessao.txt and modo-local.txt

login.c  (sign-in screen; owns focus)
  ├── lsrv_* (loginservidor.c)   ⋮ button, menu, Connect / Review / Official dialogs
  │      └── servidor_* (servidor.c)   URL check, discovery thread, trust, switch, servidor.json
  │             └── nuvem_definir() (nuvem.c)   swaps the active endpoint, guarded by a mutex
  └── "Use without an account" → sessao_entrar_local() → app.c opens the home (login_local())
```

**Order of a server switch.** Wait until no sign-in request is in flight (`sessao_ocupada()`),
erase the account (`ajustes_esquecer_conta`: session, Trakt/Simkl/Floppy/WeTrakr, home rows, pinned
lists, sync caches), then `nuvem_definir(url, key, qrBase)`. Applying the same endpoint again keeps
the session.

**Auth headers.** `sb_publishable_…` keys are not JWTs, so they go only in `apikey`, and
`Authorization: Bearer` carries only a user token. Legacy JWT anon keys still go in both headers.

## 5. File-by-file changes

### New files

| File | Purpose |
|------|---------|
| `src/servidor.h`, `src/servidor.c` | Server model. URL normalization (http/https only; rejects credentials, `?`, `#`, spaces and control characters; drops a typed `/.well-known/nuvio`), discovery parser, `servidor_host_publico` (port of NuvioTV `isPublicServerHost`), `servidor_e_oficial`, async discovery thread (10 s timeout, 64 KB cap, no https→http redirect), switch/forget, and `servidor.json` storage (schema v2; no file means the official server). Error messages use NuvioTV's `custom_server_error_*` wording. |
| `src/loginservidor.h`, `src/loginservidor.c` | The ⋮ button and what it opens. **Menu:** "Use official server" (only while a private server is active) and "Connect to custom server". **Connect:** a URL field (system keyboard in URI mode), Cancel / Check server. **Review:** backend found, public key found, and an orange trust warning chosen by public/private host and http/https; Cancel (focused) / I trust this server. **Official:** a confirmation dialog. Back closes the menu unless a switch is pending. |
| `src/addonslocal.h`, `src/addonslocal.c` | Addons in local-only mode, saved in `addons-locais.txt` (`<1\|0>\t<name>\t<manifest URL>`). Never uploaded. |
| `android/app/src/main/res/xml/network_security_config.xml` | Cleartext allowed (LAN servers), system CAs, plus user CAs in `debug-overrides` only. |
| `tests/servidor.sh`, `tests/servidor.c` | Discovery, trust, switch and isolation tests against a local fake server written in Python. |
| `tests/modolocal.sh`, `tests/modolocal.c` | Local-only mode across restarts, sign-in replacing it, saving the local addon list. |
| `tests/nuvem_oficial.sh`, `tests/nuvem_oficial.c` | A build with no server settings gets the official server; a build's own values take priority. |
| `tests/login_shot.sh`, `tests/login_shot.c` | Desktop screenshot of the sign-in screen (needs SDL2_image and SDL2_ttf). |

### Changed files

| File | Change |
|------|--------|
| `src/nuvem.c`, `src/nuvem.h` | **Built-in official server**: `https://api.nuvio.tv`, the public publishable key, and `https://nuvio.tv/tv-login`. It is used only when the build supplies neither a URL nor a key; `-DNV_SEM_OFICIAL` turns it off. New `nuvem_definir`, `nuvem_modo_proprio`, `nuvem_padrao_pronto/url/anon`, `nuvem_chave_publicavel`. The active endpoint is protected by a mutex (`endTrava`) and copied before each request. |
| `src/login.c`, `src/login.h` | Restored from `HEAD`, then edited lightly: ⋮ button left of the logo, smaller QR code, "Use without an account" pill below the e-mail button, UP from the top row focuses ⋮, capability-aware QR/e-mail buttons, forgets a private server when no one is signed in, new `login_local()`. |
| `src/sessao.c`, `src/sessao.h` | `sessao_ocupada()`. Local-only mode: `sessao_local`, `sessao_entrar_local`, `sessao_sair_local`, `sessao_dentro` (stored in `modo-local.txt`; a real session overrides it). |
| `src/app.c` | Opens the home in local-only mode at startup and after choosing it. Signing in clears local-only mode. Home, notice, clock-island and reminder checks use `sessao_dentro()` instead of `sessao_logada()`. |
| `src/main.c` | `servidor_ao_trocar` + `servidor_carregar` between `nuvem_configurar` and `sessao_iniciar`; loads local addons in local-only mode. |
| `src/ajustes.c`, `src/ajustes.h` | Account erasure moved out into `ajustes_esquecer_conta()`, used by Sign out and by the server switch. In local-only mode the Sign out row becomes "Sign in to an account" and erases nothing. |
| `src/sync.c`, `src/addonsui.c` | Adding, editing and toggling addons works in local-only mode and saves through `addonslocal_gravar()`. |
| `src/rede.c` | `vidaaNuncaProxiar` also checks the *active* account server (`nuvem_url()`, weak symbol). |
| `src/teclado.c/.h`, `src/sistexto.h`, `NuvioActivity.kt` | New `TECLADO_TIPO_URL` / `ST_IME_URL = 3` → Android `TYPE_TEXT_VARIATION_URI` with no suggestions. |
| `android/app/src/main/AndroidManifest.xml` | `android:networkSecurityConfig="@xml/network_security_config"`. |
| `tools/env.sh` | Reports an error only when the server settings are *partly* filled in. None at all means the built-in official server is used. |
| `src/idioma_*.h` (30 files) | New strings; see [Translations](#7-translations). |
| `tests/addons_sync_ui.c`, `contaoffline.c`, `syncaddons.c`, `syncordem.c` | Stubs for the new functions. |
| `tests/explorar_shot.sh`, `fpscena_build.sh`, `herotamanho_shot.sh`, `livecat.sh`, `vidro_c9_webos_compile.sh` | Add `-DNV_SEM_OFICIAL` so builds that are meant to have no server stay offline. |

## 6. Discovery protocol (`/.well-known/nuvio`)

The user types an address such as `hub.example.com`. The app adds `https://` when no scheme is
given, then requests `GET https://hub.example.com/.well-known/nuvio`. Two document formats are
accepted.

**Self-host format** (NuvioTV `ServerDiscoveryPolicy`):

```json
{
  "version": 1,
  "service": "nuvio",
  "self_hosted": true,
  "backend_url": "https://hub.example.com/api",
  "publishable_key": "sb_publishable_…",
  "capabilities": { "email_password_auth": true, "tv_login": true }
}
```

**Hub/fork format** (for example Unitas Hub):

```json
{
  "version": 1,
  "name": "My hub",
  "backend_url": "https://hub.example.com",
  "anon_key": "eyJ…",
  "features": { "auth": true, "sync": true, "addons": true }
}
```

Rules:

- `backend_url` and a key (`publishable_key`, otherwise `anon_key`) are required.
- A field that is present must have the right value: `version` = 1, `service` = `"nuvio"`, `self_hosted` = true.
- `capabilities` values default to false. Without `capabilities`, `features.auth` turns on both sign-in methods; it counts as on unless it is false, and a document with no `features` at all counts as all on.
- At least one sign-in method must be on.
- Trailing slashes are removed. The QR approval page is `<backend_url>/tv-login`.
- The official server's own address is refused, with a pointer to "Use official server".

The server should send `Content-Type: application/json` and `Cache-Control: no-store`.

## 7. Translations

All user-facing text uses Portuguese keys, as in the rest of the code base. The new keys use the
official NuvioTV wording and were added to `src/idioma_tab.h` and all 29 sister tables (ro uk ru fr
de es it nl pl tr ptpt sv da no cs sk sl hu lt bs sr bg el id vi ja zhcn zhtw ar). The keys from
round 1 were removed again.

```bash
python3 tools/idiomas.py        # validate: 6757 entries x 29 languages ok
```

## 8. Building

### Desktop / tests
The build scripts compile every `src/*.c`, so the new files need no build-script changes.

### Android
`tools/rust-mkvcore.sh` defaults `RUSTUP_HOME`/`CARGO_HOME` to an external drive. When that drive
is not mounted, the script falls back to Homebrew `cargo`, which has no Android standard library,
yet `tools/android.sh` still exits 0. Force the rustup toolchain:

```bash
export RUSTUP_HOME=$HOME/.rustup CARGO_HOME=$HOME/.cargo PATH=$HOME/.cargo/bin:$PATH
rustup target add armv7-linux-androideabi aarch64-linux-android
tools/android.sh --debug-only            # NUVIO_APK_LITE=1 for per-ABI APKs
```

Look for `BUILD SUCCESSFUL` and a fresh `libmain.so`; don't rely on the exit code. Output:
`build/android/Nuvio-<version>-android-debug.apk` (package `casa.nuviofy.tv.strictdebug`, a
separate app from the release `casa.nuviofy.tv`).

No `local.properties` is needed for the official server. A build that sets `NUVIO_SUPABASE_URL`,
`NUVIO_SUPABASE_ANON_KEY` and `TV_LOGIN_WEB_BASE_URL` overrides the built-in values.

## 9. Tests

```bash
bash tests/servidor.sh        # discovery, trust, switch, isolation, reload (fake local server)
bash tests/modolocal.sh       # local-only mode + local addons, 3 process runs
bash tests/nuvem_oficial.sh   # built-in official server vs. build values
python3 tools/idiomas.py      # translation tables
```

Latest results:

| Check | Result |
|-------|--------|
| `tests/servidor.sh` | ok |
| `tests/modolocal.sh` | ok |
| `tests/nuvem_oficial.sh` | ok |
| `tools/idiomas.py` | ok (6757 × 29) |
| Session tests (`sessao_email`, `sessao_parcial`, `sessao_fora`, `sessao_corrida`) | ok |
| `tests/addons_sync_ui` | ok |
| `-Wall -Wextra` (macOS clang + NDK clang) on the changed files | no new warnings |
| `tests/i18n.sh` | fails with **12 problems that predate this work** (MDBList literals in `ajustes.c`), none in the new code |

`servidor.sh` covers these fake-server routes: valid, JWT key, no QR, QR only, no capabilities,
version 2, not self-hosted, 70 KB document (size limit), redirect, broken JSON, HTTP 500, 404, the hub
format, and returning to the official server.

## 10. Checking it on a device

```bash
adb -s <tv-ip> install -r build/android/Nuvio-<version>-android-debug.apk
adb -s <tv-ip> shell monkey -p casa.nuviofy.tv.strictdebug 1
adb -s <tv-ip> exec-out screencap -p > shot.png
adb -s <tv-ip> logcat | grep -E '\[(nuvem|servidor|sessao)\]'
adb -s <tv-ip> shell input keyevent DPAD_UP DPAD_CENTER   # focus and open the ⋮ menu
```

Checks:

1. **First launch**: the log shows `[nuvem] servidor oficial embutido`. The screen shows the QR code (`https://nuvio.tv/tv-login?code=…`), then "Sign in with email and password", then "Use without an account", with ⋮ in the top left.
2. **⋮ → Connect to custom server**: the field is empty. Type the hub address, press Check server, confirm the review screen, press I trust this server, and sign in.
3. **Restart while signed in**: the private server and its session are restored.
4. **Sign out**: the app returns to the official server, and the address must be typed again.
5. **Use without an account**: the home opens; addons can be added locally; the mode survives a restart; Settings › Account shows "Sign in to an account".

Verified on the TV: all five checks, by hand, including the trust-review screen, "Use official
server" and "Use without an account".

## 11. Known issues and follow-ups

- **Official key in source.** `src/nuvem.c` contains the official *publishable* key. NuvioMedia publishes it in its official GitHub repositories and every official client ships it, so it is not a secret.
- **`tests/login_shot.sh`** couldn't run on the dev Mac (SDL2_image and SDL2_ttf not installed).
- **Tests failing before this work.** `contaoffline`, `syncaddons`, `synccolecoes`, `syncordem` and `sync_resumo_corrida` still fail, only on stub functions that were already missing; about 20 other tests fail for unrelated reasons (for example `emcc` not installed).
- **`tools/android.sh`** exits 0 even when the Rust step fails; worth fixing separately.
