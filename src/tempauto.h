/* Auto (Temperature): switch Low / Normal / High from the laptop temperature.
 *
 * Optional feature, switched on and off with a tick in the tray menu.
 * The temperature comes from the Windows "Thermal Zone Information" counters
 * (ACPI thermal zones), so no driver is needed.
 *
 * The main program only needs to:
 *   - call tempauto_init() once the window exists,
 *   - add a tray menu item (text from tempauto_menu_text()) that calls tempauto_toggle(),
 *   - call tempauto_manual_override() when the user changes the speed by hand
 *     (this turns the feature off).
 */
#ifndef TEMPAUTO_H
#define TEMPAUTO_H

#include <windows.h>
#include "autoapp.h"  /* AUTOAPP_SPEED_* and autoapp_apply_fn */

#ifdef __cplusplus
extern "C" {
#endif

/* True while this module itself is changing the fan speed. */
extern int tempauto_applying;

/* Load the saved setting and start monitoring if it was left on. */
void tempauto_init(HWND hwnd, autoapp_apply_fn apply);

/* Turn the feature on or off (the menu tick). Shows a message and stays off if
 * no temperature sensor can be read. */
void tempauto_toggle(void);

/* The user changed the speed by hand: turn the feature off without touching the fan. */
void tempauto_manual_override(void);

/* Non-zero if the feature is currently on. */
int tempauto_is_enabled(void);

/* Localized tray menu text. */
const wchar_t* tempauto_menu_text(void);

#ifdef __cplusplus
}
#endif

#endif
