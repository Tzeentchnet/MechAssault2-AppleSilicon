#pragma once
/* macOS scheduling for the threads that make each frame (apple_frame_qos.c). */
#ifdef __cplusplus
extern "C" {
#endif

/* Called once on the guest's game thread and on the pushbuffer thread: runs the calling thread at
 * user-interactive QoS unless RECOMP_FRAME_QOS=0. `name` is for the log line. */
void apple_frame_thread_qos(const char *name);

#ifdef __cplusplus
}
#endif
