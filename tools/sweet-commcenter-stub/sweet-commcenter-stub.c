/*
 * sweet-commcenter-stub: minimal non-cellular com.apple.commcenter.xpc stub
 *
 * On baseband-less mh2lm (iPhone10,3 identity without AppleBaseband hardware),
 * stock CommCenter crashes throwing "Unable to communicate with AppleBaseband
 * driver". When com.apple.commcenter.xpc is absent altogether, SpringBoard's
 * SBTelephonyManager gets trapped in a 1.0 s infinite retry loop:
 *
 *   _handleTelephonyDaemonRestart -> handleCallControlFailure: -> updateCalls
 *   -> updateSpringBoard -> [SBIdleTimerGlobalCoordinator resetIdleTimerForReason:]
 *   -> [SBIdleTimerDescriptorFactory updateIdleTimerSettingsForTelephony:]
 *   -> [SBTelephonyManager isInEmergencyCallbackMode]
 *   -> _CTServerConnectionGetEmergencyCallBackMode -> error -> _serverConnectionDidError:
 *   -> performSelector:@selector(_handleTelephonyDaemonRestart) afterDelay:1.0
 *
 * That 1.0 s loop resets GlobalBacklightIdleTimer every second forever,
 * preventing Auto-Lock from ever triggering and causing continuous wakeups.
 *
 * This daemon owns com.apple.commcenter.xpc with zero polling, zero threads
 * when idle (dispatch_main), and answers CTServerConnection XPC queries with
 * clean no-error / no-baseband replies (in particular ECM = false).
 */

#include <dispatch/dispatch.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef void *xpc_object_t;
typedef xpc_object_t xpc_connection_t;
typedef const void *xpc_type_t;
typedef void (^xpc_handler_t)(xpc_object_t object);

#define XPC_CONNECTION_MACH_SERVICE_LISTENER (1ULL << 0)

extern const struct _xpc_type_s _xpc_type_dictionary;
extern const struct _xpc_type_s _xpc_type_connection;
extern const struct _xpc_type_s _xpc_type_error;
#define XPC_TYPE_DICTIONARY (&_xpc_type_dictionary)
#define XPC_TYPE_CONNECTION (&_xpc_type_connection)
#define XPC_TYPE_ERROR      (&_xpc_type_error)

extern xpc_type_t xpc_get_type(xpc_object_t object);
extern xpc_connection_t xpc_connection_create_mach_service(const char *name,
                                                         dispatch_queue_t targetq,
                                                         uint64_t flags);
extern void xpc_connection_set_event_handler(xpc_connection_t connection,
                                             xpc_handler_t handler);
extern void xpc_connection_resume(xpc_connection_t connection);
extern void xpc_connection_cancel(xpc_connection_t connection);
extern void xpc_connection_send_message(xpc_connection_t connection,
                                        xpc_object_t message);
extern pid_t xpc_connection_get_pid(xpc_connection_t connection);
extern xpc_object_t xpc_dictionary_create_reply(xpc_object_t original);
extern xpc_object_t xpc_dictionary_get_value(xpc_object_t xdict, const char *key);
extern const char *xpc_dictionary_get_string(xpc_object_t xdict, const char *key);
extern void xpc_dictionary_set_bool(xpc_object_t xdict, const char *key, bool value);
extern void xpc_dictionary_set_int64(xpc_object_t xdict, const char *key, int64_t value);
extern char *xpc_copy_description(xpc_object_t object);
extern void xpc_release(xpc_object_t object);

static int g_log_count = 0;
static const int kMaxLogLines = 48;

static void log_request(pid_t pid, xpc_object_t event) {
    if (g_log_count >= kMaxLogLines) return;
    g_log_count++;
    const char *req = xpc_dictionary_get_string(event, "kRequest");
    char *desc = xpc_copy_description(event);
    FILE *fp = fopen("/tmp/sweet-cc-stub.log", "a");
    if (fp) {
        fprintf(fp, "#%02d pid=%d kRequest=%s desc=%.240s\n",
                g_log_count, (int)pid, req ? req : "(none)", desc ? desc : "(null)");
        fclose(fp);
    }
    if (desc) free(desc);
}

static void handle_peer(xpc_connection_t peer) {
    xpc_connection_set_event_handler(peer, ^(xpc_object_t event) {
        xpc_type_t type = xpc_get_type(event);
        if (type == XPC_TYPE_DICTIONARY) {
            pid_t pid = xpc_connection_get_pid(peer);
            log_request(pid, event);

            xpc_object_t reply = xpc_dictionary_create_reply(event);
            if (reply) {
                if (xpc_dictionary_get_value(event, "kRegistrationEmergencyCallBackMode")) {
                    xpc_dictionary_set_bool(reply, "kRegistrationEmergencyCallBackMode", false);
                }
                xpc_connection_send_message(peer, reply);
                xpc_release(reply);
            }
        } else if (type == XPC_TYPE_ERROR) {
            xpc_connection_cancel(peer);
        }
    });
    xpc_connection_resume(peer);
}

int main(void) {
    dispatch_queue_t q = dispatch_queue_create("com.sweet.commcenter-stub", DISPATCH_QUEUE_SERIAL);
    xpc_connection_t listener = xpc_connection_create_mach_service(
        "com.apple.commcenter.xpc", q, XPC_CONNECTION_MACH_SERVICE_LISTENER);
    if (!listener) {
        fprintf(stderr, "sweet-commcenter-stub: failed to create listener\n");
        return 1;
    }

    xpc_connection_set_event_handler(listener, ^(xpc_object_t event) {
        if (xpc_get_type(event) == XPC_TYPE_CONNECTION) {
            handle_peer((xpc_connection_t)event);
        }
    });
    xpc_connection_resume(listener);

    dispatch_main();
    return 0;
}
