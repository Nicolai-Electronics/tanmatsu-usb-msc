#pragma once

#include <stdbool.h>
#include <stdint.h>

// What the USB host does with the drives, and when the app may leave.
//
// This file has no ESP-IDF dependencies, so that it can be tested on a PC (make test). Times are in milliseconds.
//
// A USB mass storage device can't see filesystem mounts, so whether the host uses a drive is derived from
// the SCSI commands it sends:
// - Linux locks removable media while it is open (mounted) with PREVENT ALLOW MEDIUM REMOVAL, and macOS until it
//   ejects it. All transfers take place while the drive is locked. The exception is a look at the start of the
//   drive when Linux connects, which does not count as use.
// - Windows only locks a FAT volume while it is dirty, and a clean volume is still mounted. Any other transfer on
//   an unlocked drive means that the host works without locks, and uses the drive until it ejects it.
//
// A host that is done with the drives and a host that goes to sleep both suspend the bus, and so does an
// unplugged cable. What the host sends before that makes the difference:
// - Eject: START STOP UNIT with "load eject", for that drive only.
// - Safe removal by Linux ("udisksctl power-off"): START STOP UNIT without "load eject" to one of the drives,
//   while it is locked, then SET CONFIGURATION 0 for the device.
// - Sleep: Linux sends nothing. Windows stops all drives, also the mounted ones, so a stop alone means nothing.
//
// A computer that wakes up from hibernation may first start another kernel, which locks and unlocks the drives.
// The kernel that was hibernated then goes on with its mounted drives, and does not lock them again. So a drive
// that was in use when the host was suspended stays in use until it is unlocked after the last connect.

#define HOST_MAX_DRIVES 2

#define HOST_SETTLE_MS   2000   // After an eject, wait this long for the host to do something else before leaving
#define HOST_WRITING_MS  1000   // The host counts as writing for this long after a write
#define HOST_CONFIRM_MS  10000  // A second press counts as confirmation for this long after the first
#define HOST_PROBE_BYTES 4096   // An unlocked read of at most this size at the start of a drive is not use

typedef struct {
    bool shared;  // Exposed to the host, set before USB starts

    // Written by the USB task
    volatile bool ejected;     // Medium removed by the host, reported as not present until the host loads it again
    volatile bool stopped;     // Stopped without an eject while locked
    volatile bool locked;      // Media removal prevented by the host
    volatile bool unlocked;    // Used by a host that works without locks
    volatile bool was_in_use;  // In use at a suspend
    volatile bool let_go;      // Unlocked by the host since the last connect
    volatile bool failed;      // A read or write failed
} host_drive_t;

typedef struct {
    // Written by the USB task
    host_drive_t      drives[HOST_MAX_DRIVES];  // Indexed by LUN
    volatile bool     attached;                 // Configured by a host at least once
    volatile bool     connected;                // Configured by the host and not suspended
    volatile bool     released;                 // Unconfigured by the host
    volatile bool     write_busy;               // A write command is not done yet
    volatile uint32_t last_event;               // Last change of any of the above, or last transfer
    volatile uint32_t last_write;
    volatile uint32_t sectors_read;     // In units of 512 bytes
    volatile uint32_t sectors_written;  // In units of 512 bytes

    // Written by the main task
    volatile bool closed;   // The app is leaving, no more transfers are accepted
    bool          refused;  // Leave requested while the host was writing
    bool          asked;    // Leave requested while the host uses a drive, waiting for a second press
    uint32_t      asked_at;
} host_state_t;

typedef enum {
    HOST_ADVICE_CONNECT = 0,   // No host yet
    HOST_ADVICE_SAFE,          // No drive in use
    HOST_ADVICE_IN_USE,        // The host uses a drive
    HOST_ADVICE_LOST,          // The host is gone or asleep, and did not eject the drive it uses
    HOST_ADVICE_CONFIRM,       // Leave requested while a drive is in use, press again to confirm
    HOST_ADVICE_WAIT_WRITING,  // The host is writing, or did so a moment ago
} host_advice_t;

typedef enum {
    HOST_DRIVE_NOT_IN_USE = 0,
    HOST_DRIVE_IN_USE,
    HOST_DRIVE_NOT_EJECTED,  // In use by a host that is gone or asleep
    HOST_DRIVE_EJECTED,
} host_drive_status_t;

// Events, called from the USB task
void host_attached(host_state_t* host, uint32_t now);
void host_released(host_state_t* host, uint32_t now);
void host_suspended(host_state_t* host, bool suspended, uint32_t now);
void host_start_stop(host_state_t* host, uint8_t lun, bool start, bool load_eject, uint32_t now);
void host_prevent_removal(host_state_t* host, uint8_t lun, bool prevent, uint32_t now);
void host_read(host_state_t* host, uint8_t lun, bool at_start, uint32_t bytes, uint32_t now);
void host_write(host_state_t* host, uint8_t lun, uint32_t bytes, uint32_t now);
void host_write_done(host_state_t* host, uint32_t now);  // The write command is completed, also if it failed

// A read or write failed. Kept until the end, an eject by the host does not repair it.
void host_failed(host_state_t* host, uint8_t lun);

// The host may access the medium
bool host_medium_present(host_state_t const* host, uint8_t lun);

// Queries, called from the main task
bool                host_drive_in_use(host_state_t const* host, uint8_t lun);
host_drive_status_t host_drive_status(host_state_t const* host, uint8_t lun);
bool                host_any_in_use(host_state_t const* host);
bool                host_any_failed(host_state_t const* host);
bool                host_is_writing(host_state_t const* host, uint32_t now);
host_advice_t       host_advice(host_state_t const* host, uint32_t now);

// Call regularly from the main task, with leave_pressed set if the user pressed the key to leave.
// Returns true when the app should leave: the user asked for it, or the host is done with the drives.
bool host_should_leave(host_state_t* host, bool leave_pressed, uint32_t now);
