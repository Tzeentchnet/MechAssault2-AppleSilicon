#pragma once
/* Cooperative stop of the guest's threads on POSIX hosts (guest_stop.c).
 *
 * Guest threads run lifted game code, which knows nothing about the host closing its window. Once a stop
 * is requested, each guest thread leaves at the edge of its next outermost kernel call (kernel_bridge.c),
 * and its blocked waits and sleeps end early (Win32CompatSetThreadStop). */
#ifdef __cplusplus
extern "C" {
#endif

/* Any thread, any number of times; the first call starts the clock. */
void xbox_GuestStopRequest(void);
int  xbox_GuestStopRequested(void);

/* 1 = guest threads should leave now. After a request this waits for open save files to close, and for a
 * short quiet time after the last one, but never longer than two seconds. */
int  xbox_GuestStopDue(void);

/* A save file opened for writing, and its last handle closed. */
void xbox_GuestSaveOpened(void);
void xbox_GuestSaveClosed(void);

/* Spawned guest threads. Enter returns 0 once the workers have been joined: the thread must then end
 * without touching guest memory. Leave is the thread's last act involving guest state. */
int  xbox_GuestWorkerEnter(void);
void xbox_GuestWorkerLeave(void);

/* Waits until no worker is left, then refuses new ones. 0 = some still run after timeout_ms: guest memory
 * must stay mapped. */
int  xbox_GuestStopJoinWorkers(unsigned timeout_ms);

#ifdef __cplusplus
}
#endif
