/*
 * frame_link - carries native-resolution frames out of RetroArch's process.
 *
 * Kept separate from shim.c so that file stays about one thing: forwarding the
 * libretro API. Everything about sockets, buffering and dropping lives here.
 *
 * The transport is a loopback TCP connection to the RetroAI-Scaler app, which
 * gate 1 measured working from RetroArch's own process: SELinux checks
 * name_connect against the port's type, not the peer's domain, and never
 * consults the per-app MLS categories that rule out unix sockets between two
 * apps. That leaves this side as plain C with no JNI, no reflection and no
 * Binder.
 *
 * The rule everything here is shaped by: A CRASH OR A STALL HERE IS A CRASH OR
 * A STALL IN RETROARCH. So retro_run's thread only ever memcpys into a
 * preallocated slot and posts a semaphore; it never allocates, never touches
 * the socket, and never holds a lock across anything that can block. When the
 * app is not connected it does not even do that - publish returns immediately.
 */
#ifndef RETROAI_FRAME_LINK_H
#define RETROAI_FRAME_LINK_H

#include <stdbool.h>
#include <stddef.h>

/* Spawn the connect-and-send thread. Safe to call once, at core load. */
void frame_link_start(void);

/* Join the thread and close the socket.
 *
 * Not currently called from anywhere, on purpose. retro_deinit would be the
 * obvious place and is the wrong one: RetroArch calls deinit and then init
 * again on the same loaded library when content restarts, while the one-time
 * setup that starts this thread does not run twice - so stopping there would
 * leave the link dead for the rest of the session. The thread costs one
 * blocked wait per second and dies with the process. */
void frame_link_stop(void);

/* Allocate the slot ring, from retro_get_system_av_info's max geometry.
 * Deliberately NOT lazy on the frame path - allocation there is exactly the
 * kind of unbounded pause retro_run must never take. */
bool frame_link_alloc(unsigned max_width, unsigned max_height);

/* libretro pixel format (0 = 0RGB1555, 1 = XRGB8888, 2 = RGB565) and rotation,
 * recorded as the environment callback sees them and reported per frame. */
void frame_link_set_format(unsigned pixel_format);
void frame_link_set_rotation(unsigned rotation);

/*
 * Tell the app this core renders on the GPU, so no CPU frames will ever come.
 *
 * Without this the failure is silent and slow in the worst way: the link
 * connects, the app waits, no frame ever arrives, and four seconds later the
 * watchdog kills the service reporting that screen capture produced nothing -
 * which is not what happened and points at the wrong thing entirely. A core
 * that asked for hardware rendering is a fact the shim knows the instant it is
 * asked, so it says so.
 */
void frame_link_set_hw_render(bool hardware_rendered);

/*
 * Tell the app which core is behind us.
 *
 * Resolution cannot identify a console on its own: fceumm crops NES overscan by
 * default and emits 248x224, nearer to SFC's 256x224 than to the NES's own
 * 256x240, so matching on size picks the wrong console for the commonest NES
 * core there is. The core's filename is not ambiguous and we are holding it.
 */
void frame_link_set_core(const char *core_file);

/*
 * Tell the app the installed core is older than the one its APK carries, so it
 * can say so. Nothing else can work this out: the app cannot read RetroArch's
 * core directory, and RetroArch never re-installs a core on its own.
 */
void frame_link_set_stale(bool stale);

/*
 * Tell the app RetroArch is about to draw a message of its own.
 *
 * In direct mode the app shows the CORE's frame, which is taken before
 * RetroArch composites its OSD on top - so RetroArch's own notifications, the
 * save-state confirmations and the fast-forward indicator, are behind the
 * overlay and invisible. The app answers by standing the overlay down for a
 * moment, which reveals RetroArch's real output with its real message, rather
 * than reimplementing any of them.
 *
 * `name` is a short literal ("save", "load"). Events coalesce: two inside one
 * send tick are still one thing to say.
 */
void frame_link_post_event(const char *name);

/* Fast-forward runs for as long as the button is held, so it is a state rather
 * than an event - the app keeps the overlay down for the whole of it. */
void frame_link_set_fast_forward(bool on);

/* Called from retro_run. `data` must be real pixels: the caller has already
 * rejected NULL and RETRO_HW_FRAME_BUFFER_VALID. */
void frame_link_publish(const void *data, unsigned width, unsigned height,
                        size_t pitch);

/* Counters for the periodic log line. */
void frame_link_stats(unsigned long *published, unsigned long *dropped,
                      bool *connected);

#endif /* RETROAI_FRAME_LINK_H */
