#pragma once

#include <glib.h>

typedef void (*GlobalShortcutActivatedCallback)(const char *activation_token, gpointer user_data);

typedef enum {
    GLOBAL_SHORTCUT_ALLOWED,
    GLOBAL_SHORTCUT_DECLINED,
    GLOBAL_SHORTCUT_FAILED /* no answer: the desktop doesn't support it, for one */
} GlobalShortcutAnswer;

typedef void (*GlobalShortcutAnswerCallback)(GlobalShortcutAnswer answer, gpointer user_data);

/* Asks the desktop for the shortcut. It may show a dialog, until the user allows it. */
void global_shortcut_setup(GlobalShortcutActivatedCallback callback,
                           GlobalShortcutAnswerCallback answered, gpointer user_data);
void global_shortcut_destroy(void);
