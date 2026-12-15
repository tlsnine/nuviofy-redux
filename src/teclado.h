// ON-SCREEN KEYBOARD, the shared typing surface.
//
// WHY IT EXISTS: the search screen already had a 6x6 grid of `a-z0-9` (busca.c:106), made exactly for
// this alphabet and for the D-pad. When the pairing code needed typing, the obvious way out was to copy
// that grid into the friends screen, and a second grid is the start of two that diverge: one gets the
// bigger delete key and the other does not; one changes alphabet and the other falls behind.
//
// WHAT IS TRULY SHARED: the ALPHABET (teclado_alfabeto, which busca.c also uses) and this MODAL. The grid
// embedded in the search screen stays there because it is not modal: it shares focus with the result rows
// on the right, and turning that into a layer on top would change the whole search screen, which is not
// the business of whoever only wants to type six characters.
//
// THE SHAPE: a two-column island. On the LEFT the context, the title, the hint, the field and the modes
// (TV keyboard | speak | type from the phone), and, with the phone open, the QR below them, inside the modal.
// On the RIGHT the grid and the row delete / clear / done.
//
// FOCUS FOLLOWS THE DRAWING: LEFT on the first column of any grid row enters the left column; RIGHT returns
// to the key it came from. Inside there, the field is on top and the segments below (UP/DOWN), and
// LEFT/RIGHT move between the segments. UP from the first grid row does nothing.
//
// THE ALPHABET BELONGS TO THE CALLER, always: only what it passed can be typed. The modal was born for the
// pairing code (six characters of `a-z0-9`), and this keyboard stays the same. The space exists where the
// alphabet has it.
#ifndef NV_TECLADO_H
#define NV_TECLADO_H
#include <SDL2/SDL.h>
#include "arteurl.h"

// Os 36 caracteres da grade, em ordem de leitura (6 fileiras de 6).
const char *teclado_alfabeto(void);

// 64 and not 24: an IPTV portal address ("meu-portal.exemplo.tv:8080") does not fit in 24, and the text
// field the modal already uses when the boxes get narrow scrolls to the end: long text has always been
// drawable here.
#define TECLADO_MAX 64
// LONG FIELD cap: whoever asks for `max` above TECLADO_MAX gets up to this. It exists for the SpatialPosters
// configuration token (hundreds of characters) and for the auto-play regex, which the official app keeps up
// to 500 (FR_REGEX_MAX): with 400, a 450-character regex coming from the account was cut just by opening the
// field and pressing OK, and the cut went back to the account. In BYTES (the text is UTF-8). Whoever passes
// TECLADO_MAX or less stays the same.
// Posters Plus templates share the poster URL limit, including native/phone input.
#define TECLADO_LONGO (NV_ARTE_URL_MAX - 1)

// Opens the modal. `titulo` is the top line ("Código do amigo"), `dica` the support line just below, and
// `max` the character cap (limited to TECLADO_MAX). Both sentences go through i18n when drawn, like all the
// app's text.
void teclado_abrir(const char *titulo, const char *dica, int max);

// The same modal with its OWN ALPHABET and initial value. `alfabeto` NULL falls back to the default a-z0-9;
// an alphabet bigger than 36 gets rows (up to 7 characters) and, past 42, columns (13, then up to 20: see
// TE_COLS_LONGO in teclado.c and #88); a smaller one shrinks the grid. `inicial` NULL starts empty.
//
// AN ALPHABET WITH BOTH CASES BECOMES LAYERS (see CAMADAS in teclado.c): instead of a-z, A-Z, digits and
// symbols all in view, the grid shows 0-9 and a-z in 10 columns, with an UPPERCASE key (one OK = only the
// next letter, two = locked, three = off) and, if the symbols do not fit next to the "z", a key that switches
// to the SYMBOLS layer. The set that can be typed stays exactly that of the alphabet: an uppercase letter it
// does not have does not come out, and an alphabet without both cases gets no key at all.
//
// It exists because a portal address needs dot, colon and hyphen, and a MAC needs only 0-9a-f and colons:
// different grids, one modal only. See the note at the top: the wrong way out would be a second modal.
void teclado_abrir_com(const char *titulo, const char *dica, int max,
                       const char *alfabeto, const char *inicial);
// Opt-in after opening an optional field: Concluir may submit empty text to
// clear its saved value. Every new keyboard resets this to disabled.
void teclado_permitir_vazio(int permitir);
// After teclado_abrir_com: what kind of field this is. SENHA shows one dot per character; EMAIL and SENHA ask
// the system (Android) for the right keyboard. The next opening goes back to TEXTO.
// EMAIL and SENHA (#216) also remove the phone mode: whoever signs in by e-mail is whoever has no phone at
// hand. EMAIL gets 13 columns and a row of shortcuts (.com, @gmail.com...); SENHA gets "mostrar/ocultar".
// Where the system keyboard opens on its own (Android), it already opens here.
// URL (self-hosted server address): asks the system for the address keyboard (no autocorrect, "/" and
// "." on the first page); the grid and the phone stay available.
enum { TECLADO_TIPO_TEXTO = 0, TECLADO_TIPO_EMAIL, TECLADO_TIPO_SENHA, TECLADO_TIPO_URL };
void teclado_tipo(int tipo);
// Password: dots (1) or text (0). Whoever opens can start by showing it; whoever closes reads what the
// person chose.
void teclado_mascarar(int liga);
// After teclado_abrir_com: text that arrives from the PHONE or the system keyboard keeps the non-ASCII
// characters (n with tilde, accents, emoji) whole, instead of discarding them. For the regex: "Espa(ñ|n)ol|🇪🇸"
// without them became "Espa(|n)ol||", and the empty alternative matches EVERYTHING. The TV grid keeps the
// caller's alphabet. The next opening goes back to ASCII only.
void teclado_aceitar_utf8(int liga);
// Context line of the NEXT modal ("Contas e serviços · Chaves"), in uppercase above the title. Consumed by the
// following opening.
void teclado_contexto(const char *kicker);
int  teclado_mascarado(void);
int  teclado_aberto(void);
// For tests: focus on the left column (0 on the grid; 1 field, 2 Speak, 3 Type from the phone, 4 the TV keyboard
// segment).
int  teclado_foco_campo(void);
// For tests: layer in view (0 letters, 1 symbols) and uppercase (0 off, 1 only the next letter, 2 locked).
int  teclado_camada(void);
int  teclado_caixa(void);
// For tests: pretends what exists on this device (TV keyboard, voice, phone); -1 returns each one to what the
// device reports.
void teclado_teste_modos(int ime, int voz, int cel);
// For tests: which part of the modal the focus is on.
enum { TECLADO_FOCO_ESQUERDA = 0, TECLADO_FOCO_CARACTERE, TECLADO_FOCO_MEIO, TECLADO_FOCO_ACOES };
int  teclado_foco_tipo(void);
// For tests: pretends which row of the segmented control each mode fell into (the real break is measured in the
// drawing and depends on the language). Valid until the next drawing.
void teclado_teste_quebra(int f0, int f1, int f2);
void teclado_evento(const SDL_Event *e);
void teclado_atualizar(float dt, Uint32 agora);
void teclado_desenhar(Uint32 agora);

// What happened, CONSUMED ON READ (same contract as recomenda_pediu_abrir): whoever asks twice gets TECLADO_NADA
// the second time, and does not act twice on the same OK.
enum { TECLADO_NADA = 0, TECLADO_PRONTO, TECLADO_CANCELOU };
int  teclado_resultado(void);
// What was typed. Stays valid after teclado_resultado(); only the next opening clears it.
const char *teclado_texto(void);
// Clears what was typed (password): whoever read teclado_texto() no longer needs it.
void teclado_esquecer(void);

#endif
