/* The program modules make.sh links into settings beside settings.c, as
 * doubles for the harnesses that include settings.c without them: auth.c
 * (the PAM conversation of the password row) and files.c (the file chooser
 * of the wallpaper row). The settings row table reaches both; a harness that
 * starts either has gone where it was not meant to, and aborts. Included
 * after settings.c (auth.h, files.h). */
#ifndef SETTINGS_MODULES_DOUBLE_H
#define SETTINGS_MODULES_DOUBLE_H

#include <stdlib.h>

int auth_start(struct auth *a, const char *service, const char *user, int what)
{
    (void)a; (void)service; (void)user; (void)what;
    abort();
}
int auth_read(struct auth *a) { (void)a; abort(); }
int auth_answer(struct auth *a, const char *text) { (void)a; (void)text; abort(); }
void auth_stop(struct auth *a) { (void)a; }
int files_pick(const char *dir, const char *keep, const char *type, const char *what, char *out, size_t size)
{
    (void)dir; (void)keep; (void)type; (void)what; (void)out; (void)size;
    abort();
}
int files_close_asked(void) { return 0; }

#endif
