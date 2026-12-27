#pragma once

#include <glib.h>

/* Implemented in main.c, used by the settings dialog. */

void request_loader_cancel(void);
void force_next_dictionary_directory_rescan(void);

/* Asks for the global shortcut or gives it back, as the setting says */
void update_global_shortcut(void);

/* Snapshot of the loaded dictionaries: GPtrArray<DictEntry*>, each ref'd. */
GPtrArray* collect_fts_build_entries(void);
