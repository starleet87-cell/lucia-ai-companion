/* See notify.h. One copy of the console-notification call, shared by the payload variants. */
#include "notify.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include <ps5/klog.h>

/* The SDK's documented notification request. It is not in a public header. */
typedef struct notify_request {
    char useless1[45];
    char message[3075];
} notify_request_t;
int sceKernelSendNotificationRequest(int, notify_request_t *, size_t, int);

void
shvi_notify(const char *fmt, ...) {
    notify_request_t req;
    memset(&req, 0, sizeof(req));
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(req.message, sizeof(req.message), fmt, ap);
    va_end(ap);
    klog_puts(req.message);
    sceKernelSendNotificationRequest(0, &req, sizeof(req), 0);
}
