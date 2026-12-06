/* uninstall.h - "Remove HearBridge" (#60): home tile, state folder, and the
 * copies of the ELF that a loader would start again on the next boot.
 * HearBridge never installs itself into a loader, so it can only disable
 * the copies it finds in the usual autoload folders (renamed to
 * .elf.disabled, never deleted). A marker outside the state folder keeps
 * a copy started by any other loader quiet: such a start exits at once,
 * with no toast. Starting the ELF twice within HB_UN_REENABLE_S seconds
 * turns HearBridge back on. */
#ifndef HEARBRIDGE_UNINSTALL_H
#define HEARBRIDGE_UNINSTALL_H

#define HB_UN_MARK        "/data/hearbridge.uninstalled"
#define HB_UN_REENABLE_S  90

/* Pure. 1 when a file name is a HearBridge ELF ("HearBridge-PS5-1.4.3.elf",
 * "hearbridge.elf", any case). */
int hb_un_is_our_elf(const char *name);

/* Pure. Start with the marker present. last = time of the previous blocked
 * start written in the marker (0 = none yet), now = time(NULL).
 * 1 = turn HearBridge back on (second start within HB_UN_REENABLE_S),
 * 0 = stay quiet and exit. */
int hb_un_reenable(long last, long now);

/* Console. Call first thing in main(). 1 = HearBridge was removed: exit
 * now, silently. 0 = run (no marker, or re-enabled; the marker is gone). */
int hb_un_blocked(void);

/* Console, while logging still works: remove the home tile and disable
 * autoload copies. Returns how many ELF copies were disabled. */
int hb_un_prepare(void);

/* Console, after the log is closed and the lock released: delete the state
 * folder (dir), write the marker and show the final toast. */
void hb_un_finish(const char *dir, int disabled);

#endif
