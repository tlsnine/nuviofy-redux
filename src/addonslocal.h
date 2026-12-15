#ifndef NV_ADDONSLOCAL_H
#define NV_ADDONSLOCAL_H

// ADDONS OF LOCAL-ONLY MODE (sessao.h, "Usar sem conta"). With an account the list comes from
// the account (sync.c); without one there is nowhere to fetch it from, so the addons the person
// adds on this TV are kept here, in addons-locais.txt (dados.h), one per line:
//   <1|0 enabled>\t<name>\t<manifest URL>
// They belong to this TV only and are never sent anywhere.

// Applies the saved list over whatever the package brought (art/addons.txt). A missing or empty
// file keeps the package list. Main thread.
void addonslocal_carregar(void);

// Saves the CURRENT list (addons_exportar), including what was turned on or off. Main thread.
// Returns 1 when written.
int addonslocal_gravar(void);

#endif
