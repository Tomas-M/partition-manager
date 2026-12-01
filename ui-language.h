#ifndef PARTITION_MANAGER_UI_LANGUAGE_H
#define PARTITION_MANAGER_UI_LANGUAGE_H

#include <libintl.h>
#include <locale.h>

#define N_(message) (message)

/* Bind the standalone application's gettext domain at startup. */
static inline void init_translations(void)
{
    setlocale(LC_ALL, "");
    bindtextdomain("partition-manager", LOCALEDIR);
    bind_textdomain_codeset("partition-manager", "UTF-8");
}

/* Empty labels must stay empty. */
static inline const char *tr(const char *message) __attribute__((format_arg(1)));
static inline const char *tr(const char *message)
{
    return message && *message ? dgettext("partition-manager", message) : message;
}

#endif
