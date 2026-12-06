/* takeover.h - a newly started copy cleanly replaces a running one (#25)
 * and shows up as "hearbridge.elf" in the process list (#24).
 * Developed by X-F1REBALL-X. */
#ifndef HEARBRIDGE_TAKEOVER_H
#define HEARBRIDGE_TAKEOVER_H

#define HB_PROC_NAME "hearbridge.elf"

/* Name this process (p_comm, what process lists show) like other PS5
 * payloads do: thr_set_name on the main thread. */
void hb_set_proc_name(const char *name);

/* pid of another running process with this name, or -1. */
long hb_find_pid(const char *name);

/* Wait up to ms for pid to be gone. 1 = gone. */
int hb_wait_pid_gone(long pid, int ms);

/* 1 = something on 127.0.0.1:port answers GET /ping like a HearBridge page. */
int hb_page_is_ours(int port);

/* The page port is still held. Only when it answers like HearBridge: ask it
 * to stop with the stop file, SIGTERM/SIGKILL a confirmed older HearBridge
 * pid (see hb_force_replace), wait up to ms for the port. A port held by
 * another app is left alone. 0 = it was free, 1 = freed, -1 = still held. */
int hb_port_takeover(int port, const char *stop_path, const char *lock_path, int ms);

/* Force an older HearBridge off the machine. A process is only stopped when
 * it is confirmed as HearBridge: the live pid in our lock file, or a
 * process named hearbridge.elf while one of our page ports answers /ping
 * with hb-ok. Never by a generic name like payload.elf, which other
 * payloads carry too. */
void hb_force_replace(const char *stop_path, const char *lock_path);

#endif
