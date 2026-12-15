// SYSTEM TEXT: the device keyboard (IME) and voice for the app's text fields
// (Spotlight, Search and the modal of keyboard.c).
//
// WHY IT EXISTS (owner's report on the TCL, Android 14, 01/10/2026): in Spotlight he
// "cannot click the text field, only the keyboard", and wanted DICTATION. The TCL
// remote's microphone sends ASSIST, which Android hands to Gemini and never to the app
// (KeyEvent: "not delivered to applications"); the dictation has to come from inside the app.
//
// WHAT ANDROID DOES (NuvioActivity.kt):
//   - KEYBOARD: an invisible EditText takes focus and calls the system IME (Gboard; the
//     TCL keyboard has its own microphone: its dictation arrives as normal text). On each
//     change the WHOLE text comes here, with the composition in progress: the app field
//     mirrors the IME's, it never adds letter by letter, which is why dictation,
//     autocorrect and delete work without counting keys. Done/Back close the IME and
//     return focus to SDL. SDL 2.30's SDL_StartTextInput was NOT used: it generates a fake
//     KEYDOWN for each ASCII letter (SDLInputConnection.updateText), and the fake space and
//     backspace turned into "OK" and "close" on the app's screens.
//   - VOICE: android.speech.SpeechRecognizer INSIDE the app, with the RECORD_AUDIO
//     permission requested on first use (the owner: "the app didn't even ask for mic
//     permission like others do"); partials appear in the field while the person speaks,
//     and the sound level (onRmsChanged) animates the microphone. Without a recogniser,
//     or with the permission denied, it falls back to the system voice screen
//     (RecognizerIntent); without that too, it opens the system keyboard and warns that
//     its microphone dictates.
//
// OUTSIDE ANDROID (LG, Samsung, Mac) none of this exists: st_*_disponivel() = 0 and the
// screens stay as they were (in Spotlight, the app keyboard opens with OK on the field).
// What is known, NOTHING tested on a TV (01/10/2026):
//   - LG: the app uses the factory libSDL2; SUSPECTED that its SDL_StartTextInput does not
//     raise the webOS keyboard (research in spotlight.h, "LG E O TECLADO DO SISTEMA"; the
//     line "[spotlight] lg sdl ... osk=N" in the log will say). The right path would be to
//     embed the SDL-webOS from webosbrew.
//   - Samsung .tpk (.NET host, Voz.cs) and .wgt (<input> of tizen-shell.html):
//     st_voz_disponivel() and the search's microphone button. st_voz_iniciar opens the
//     Samsung keyboard, the state stays ST_DIGITANDO and st_aviso() says to press the
//     remote's microphone (the keyboard does not listen yet). The keyboard covers the
//     screen: the text only reaches the field when it closes (ST_FIM). In .wgt,
//     st_ime_disponivel() also allows typing on the TV keyboard; in the release .tpk,
//     typing stays on the app keyboard.
//
// For capture and testing on the Mac, NUVIO_SISTEXTO_TESTE=1 pretends it exists (opening
// only logs) and st_teste_evento injects what Android would send.
#ifndef NV_SISTEXTO_H
#define NV_SISTEXTO_H
#include <stddef.h>

// Who asked: the text that comes back is theirs alone.
enum { ST_DONO_NENHUM = 0, ST_SPOT, ST_BUSCA, ST_TECLADO };
// What is open now.
enum { ST_PARADO = 0, ST_DIGITANDO, ST_PERMISSAO, ST_OUVINDO, ST_VOZ_SISTEMA };
// Retorno de st_ler.
enum { ST_NADA = 0, ST_TEXTO, ST_FIM, ST_CANCELOU, ST_PEDE_TECLADO };

int   st_ime_disponivel(void);
int   st_voz_disponivel(void);
// Does the field open the system keyboard by itself when it appears? Only on Android
// (the owner's request); on LG/Samsung only with OK on the field.
int   st_abre_sozinho(void);
// Setting "Teclado" is valid HERE: 0 automatic, 1 only the app's grid, 2 the system
// keyboard directly. Where the setting does not exist (Mac, tests) it is always 0.
int   st_teclado_modo(void);
// 1 = "Do app" outside Android: the TV keyboard (LG/Samsung) never opens.
int   st_teclado_do_app(void);
// Opens the system keyboard with `inicial` in the field (max in bytes). 1 = opened.
int   st_ime_abrir(int dono, const char *inicial, int max);
// Type of the NEXT st_ime_abrir (consumed by it): Android opens the e-mail or the
// password keyboard (no suggestions, does not learn what was typed).
enum { ST_IME_TEXTO = 0, ST_IME_EMAIL = 1, ST_IME_SENHA = 2, ST_IME_URL = 3 };
void  st_ime_tipo(int tipo);
// Starts dictation (permission, the app's recogniser, or the fallback steps).
int   st_voz_iniciar(int dono);
// Closes the keyboard and stops the voice, if they belong to this owner.
void  st_fechar(int dono);
int   st_estado(void);
int   st_dono(void);
// Sound level while listening, 0..1.
float st_nivel(void);
// Last warning for the person (pt text, to pass through i18n), "" if none. Valid until
// the next opening.
const char *st_aviso(void);
// Once per frame by the owner. ST_TEXTO: `dst` is the WHOLE text of the field now
// (replaces, does not add). ST_FIM: the same, and the entry has ended (Done or end of
// speech). ST_CANCELOU: closed without finishing (the text that already came stays).
// ST_PEDE_TECLADO: voice does not exist here; the owner opens st_ime_abrir with its text
// (the warning already says that the system keyboard's microphone dictates).
int   st_ler(int dono, char *dst, size_t n);
// Same return and order as st_ler. The optional signal distinguishes a received empty
// value from an absence of text, including when Back arrives in the same batch. The
// owner decides whether to keep that value; closing does not complete the entry.
int   st_ler_valor(int dono, char *dst, size_t n, int *valorRecebido);

// First thing in the event loop of whoever has the field: 1 = the event was from the
// system text (the value/end-of-entry warning of entrada_texto.h, or TEXTINPUT, letters
// and Backspace that ALREADY went into the value) and must not be handled again. With
// the TV keyboard open, Backspace is NOT "delete/close" for the screen.
#include <SDL2/SDL.h>
int   st_evento(const SDL_Event *e);

// --- testes ---
// Liga/desliga o modo de teste (o mesmo de NUVIO_SISTEXTO_TESTE=1).
void  st_teste_ligar(int on);
// Raw event, in Android's format (see sistexto.c).
void  st_teste_evento(const char *ev);
#endif
