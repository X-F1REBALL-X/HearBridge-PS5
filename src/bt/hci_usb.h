/* hci_usb.h - HCI over the console's internal USB Bluetooth controller.
 *
 * Implements the hci_ops contract from hci.h on top of a FreeBSD ugen
 * node, following the Bluetooth Core spec Vol 4 Part B (USB transport):
 *   commands  -> class request on the default control pipe (bmRequestType 0x20)
 *   events    <- interrupt IN pipe
 *   ACL data <-> bulk IN / bulk OUT pipes */
#ifndef HEARBRIDGE_HCI_USB_H
#define HEARBRIDGE_HCI_USB_H

#include "hci.h"

/* Find and open the controller, filling *out on success.
 * A USB adapter is preferred when one is present; /data/hearbridge/adapter
 * can say "internal", "usb" or an explicit ugenX.Y instead. Returns 1 on
 * success, 0 on failure (out is left zeroed). */
int hci_usb_open(hci_t *out);

/* 1 when the opened controller is a USB adapter (ours alone), 0 for the
 * console's own chip (shared with the system stack). */
int hci_usb_is_external(void);

/* Node of the opened controller ("/dev/ugenX.Y"), "" before one is open. */
const char *hci_usb_node(void);

/* USB VID:PID of the opened controller (see btchip.h for the vendor).
 * Returns 1 once hci_usb_open() succeeded, else 0 with both set to -1. */
int hci_usb_chip(int *vid, int *pid);

/* Called (outside the USB completion loop) for every HCI Connection Request
 * event the controller sends, and once per pump with ev NULL. Set by main. */
extern void (*hci_usb_conn_req_hook)(hci_t hci, const unsigned char *ev, int n);

/* #34: stop reading the shared event / ACL pipes for ms, so the system
 * stack gets every packet of a device that is not ours (a pad calling in). */
void hci_usb_yield(int ms);

/* #34: what our own link needs now, so only that many reads stay armed on
 * the pipes we share with the system (see hci_usb.c, share mode). */
void hci_usb_hint(int streaming, int connecting, int sticky);

/* Diagnostics: open every /dev/ugen* node read-only, log and report (diag.h)
 * its VID:PID, names, interfaces (class/subclass/protocol) and endpoints,
 * then close it again. Nothing is sent to any device. Call before
 * hci_usb_open(). Returns the number of nodes listed. */
/* Candidate ugen nodes for Settings (no root hubs). names[i] is "/dev/ugenX.Y". */
int hci_usb_list_nodes(char names[][32], int max);

/* One real Bluetooth adapter for Settings: chip-labeled, hubs excluded. */
struct hci_usb_adapter {
    char path[32];   /* /dev/ugenX.Y */
    char label[24];  /* Realtek, CSR, Console chip, Realtek 2 */
    int vid, pid;
    int internal;
};

/* Probe every ugen (read-only): keep Bluetooth HCI only, skip hubs and
 * non-BT devices. labels are chip names with " 2" suffixes on duplicates. */
int hci_usb_list_adapters(struct hci_usb_adapter *out, int max);

int hci_usb_survey(void);

/* Read-only ugen scan: classify plugged USB Audio as Sony and/or ESP.
 * usb_audio_present stays as OR of both (compat). */
void hci_usb_audio_scan(int *sony, char *sony_name, int sony_cap,
                        int *esp, char *esp_name, int esp_cap);
int hci_usb_audio_present(char *name, int name_cap);
/* Cheap: a hash of the ugen node names in /dev (no device is opened).
 * Changes when a USB device is plugged in or out. */
unsigned hci_usb_node_sig(void);

#endif
