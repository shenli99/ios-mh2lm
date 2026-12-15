/* Shared TouchComm panel lifecycle state types and ATTN pin definition
 * used by native C++ SweetTouchPanel and SweetSynapticsTCM.
 */
#ifndef SWEET_TOUCH_PANEL_H
#define SWEET_TOUCH_PANEL_H
#include <sys/types.h>
#include <stdbool.h>
#ifdef __cplusplus
extern "C" {
#endif
enum sweet_touch_panel_state {
 SWEET_TOUCH_OFF, SWEET_TOUCH_RUNNING, SWEET_TOUCH_PAUSE_REQUESTED,
 SWEET_TOUCH_PAUSING, SWEET_TOUCH_QUIESCED, SWEET_TOUCH_RESUME_REQUESTED,
 SWEET_TOUCH_RESUMING, SWEET_TOUCH_FAILED, SWEET_TOUCH_STOPPED
};
struct sweet_touch_panel_status { uint64_t token; unsigned state, available, deep_sleep; };

/* ATTN pad: the touch interrupt is a TLMM pad (gpio122 on MH2LM). */
#define SWEET_TOUCH_IRQ_PIN 122u
#ifdef __cplusplus
}
#endif
#endif
