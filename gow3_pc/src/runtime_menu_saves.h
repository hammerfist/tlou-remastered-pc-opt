/* The save data dialog's list as a page of the game's own menu (src/menu_pc_hook.h: a copy of
 * Chapters' area page, PAGE_PC_SAVES): the rows are the game's list widget, the shown row's save
 * picture is drawn by the overlay where Chapters has its own. The dialog opens on the save
 * system's thread: it only asks, and the menu's next update (its entry hook) opens the page.
 * GOW3_NATIVE_SAVE_LIST=0 keeps the overlay list. */
#ifndef GOW3_RUNTIME_MENU_SAVES_H
#define GOW3_RUNTIME_MENU_SAVES_H
#include <stdint.h>
#include "runtime.h"
#include "runtime_menu_pc.h"

/* At hook install: the page navigation functions, and the menu update hook in place. */
void runtime_menu_saves_set_navigation(void *open, void *back, void *dispatcher);
void runtime_menu_saves_set_update_hooked(void);
/* The page was added to the menu data. */
void runtime_menu_saves_page_added(void);
/* The menu update hook's helper (menu, the update's esi). */
ABI void runtime_menu_saves_update(void *menu, uint32_t unused);
/* A list dialog's first opening (type 1 save, 2 load; delete keeps the overlay list): its rows go
 * to the page (labels UTF-8, pictures PNG paths or NULL, chapters the saves' details, the sub-chapter name first);
 * 1 when the page will show them (the dialog is then answered "cancelled"), 0 to use the overlay
 * list. */
int runtime_menu_saves_open(int type, int count, int new_first, const char *const *labels,
                            const char *const *pictures, const char *const *chapters);
/* The row chosen on the page (once; -1 none): the replayed button's dialog answers with it.
 * GOW3_MENU_SAVES_NO_SAVE: the footer's "CONTINUE WITHOUT SAVING" was pressed, the dialog is
 * answered "cancelled" (the game then asks whether to start without saving). */
int runtime_menu_saves_take_choice(void);
#define GOW3_MENU_SAVES_NO_SAVE (-2)
/* A save was deleted on the page: the dialog the button opens again shows the list again. */
#define GOW3_MENU_SAVES_REFRESH (-3)
/* 1 while the page offers to go on without saving (the save list of a new game or a chapter,
 * from the difficulty choice): the footer's Square prompt, from the text hook. */
int runtime_menu_saves_no_save_offered(void);
/* The footer's Triangle prompt (COMMENTARY ON/OFF, drawn with the Square one): GOW3_MENU_PROMPT_*
 * for src/menu_pc_hook.h's stub (shown on our page while the row can be deleted, else skipped;
 * elsewhere the game's own check). */
const int *runtime_menu_saves_commentary_flag(void);
/* The footer's Square prompt: nonzero while our page is on top without no_save (its stub skips
 * it); the stub is in. */
const int *runtime_menu_saves_square_flag(void);
void runtime_menu_saves_set_square_hooked(void);
/* 1 while the shown row is a save that Triangle deletes: the footer's Triangle prompt says so. */
int runtime_menu_saves_delete_offered(void);
/* runtime_services.c: deletes the save of the page's row `row` (moved to savedata-deleted); 0
 * when done. */
int runtime_save_page_delete(int row);
/* From the dispatcher hook: the button pressed last (the one a dialog comes from, pressed again
 * once a row is chosen). */
void runtime_menu_saves_note_button(uint32_t hash);
/* The game's Yes/No page opener (menu_exit_hook.h): saving over a save asks there first. */
void runtime_menu_saves_set_confirm(void *open);
/* A press (inside the dispatcher): 1 when it was the list's (the shown row is chosen). */
int runtime_menu_saves_button(void *menu, uint32_t hash);
/* The list's binding (runtime_menu_pc_binding, for GOW3_MENU_SAVES_OPTION). */
void runtime_menu_saves_bind(unsigned char *binding);
/* The page title, from the text hook (NULL for other ids). */
const char *runtime_menu_saves_text(Gow3TextLookup lookup, void *table, uint32_t sid);
#endif
