/* The optional components of link/modules.json as an x86-64 machine has them,
 * whichever machine runs the test: settings.c asks uname which ones are for
 * this architecture. Included before settings.c. */
#ifndef SETTINGS_ARCH_DOUBLE_H
#define SETTINGS_ARCH_DOUBLE_H

#include <string.h>
#include <sys/utsname.h>

static int x86_uname(struct utsname *u)
{
    int result = uname(u);
    strcpy(u->machine, "x86_64");
    return result;
}
#define uname x86_uname

#endif
