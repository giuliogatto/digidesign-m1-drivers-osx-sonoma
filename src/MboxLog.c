#include "MboxLog.h"

#include <os/log.h>
#include <stdarg.h>
#include <stdio.h>

void mbox_log(const char *fmt, ...) {
    char buf[640];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    os_log(OS_LOG_DEFAULT, "mbox1: %{public}s", buf);
    FILE *file = fopen("/tmp/mbox1.log", "a");
    if (file != NULL) {
        fprintf(file, "%s\n", buf);
        fclose(file);
    }
}
