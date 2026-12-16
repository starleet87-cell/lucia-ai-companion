/* On-screen notification for the PS5 loader payloads.
 *
 * The console shows a toast for each sceKernelSendNotificationRequest. The loader, the probe, and the
 * other payload variants all report their result that way. This is the one copy of that call (the
 * request struct is not in a public SDK header, so it is declared here). Every message is also echoed to
 * the kernel log (klog), so a serial/klog capture keeps the same text. Built against the ps5-payload-sdk.
 */
#ifndef SHVI_PS5_NOTIFY_H
#define SHVI_PS5_NOTIFY_H

#if defined(__GNUC__) || defined(__clang__)
#  define SHVI_NOTIFY_PRINTF __attribute__((format(printf, 1, 2)))
#else
#  define SHVI_NOTIFY_PRINTF
#endif

/* Format a message, show it as a console notification, and echo it to klog. */
void shvi_notify(const char *fmt, ...) SHVI_NOTIFY_PRINTF;

#endif /* SHVI_PS5_NOTIFY_H */
