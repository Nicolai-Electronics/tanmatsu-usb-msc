#include "host_state.h"

// The USB task may store a time that is later than the "now" of the main task, so compare with a sign
static bool within(uint32_t now, uint32_t since, int32_t duration) {
    return (int32_t)(now - since) < duration;
}

// Also called when a host wakes up and resets the bus. It does not lock its mounted drives again, so keep the locks.
void host_attached(host_state_t* host, uint32_t now) {
    host->last_event = now;
    for (int lun = 0; lun < HOST_MAX_DRIVES; lun++) {
        host->drives[lun].ejected = false;
        host->drives[lun].stopped = false;
        host->drives[lun].let_go  = false;
    }
    host->write_busy = false;
    host->released   = false;
    host->attached   = true;
    host->connected  = true;
}

void host_released(host_state_t* host, uint32_t now) {
    host->last_event = now;
    for (int lun = 0; lun < HOST_MAX_DRIVES; lun++) {
        host->drives[lun].unlocked   = false;
        host->drives[lun].was_in_use = false;
    }
    host->write_busy = false;
    host->released   = true;
    host->connected  = false;
}

void host_suspended(host_state_t* host, bool suspended, uint32_t now) {
    host->last_event = now;
    if (suspended) {
        for (int lun = 0; lun < HOST_MAX_DRIVES; lun++) {
            if (host_drive_in_use(host, lun)) {
                host->drives[lun].was_in_use = true;
            }
        }
        host->write_busy = false;
    }
    host->connected = !suspended && !host->released;
}

void host_start_stop(host_state_t* host, uint8_t lun, bool start, bool load_eject, uint32_t now) {
    if (lun >= HOST_MAX_DRIVES) {
        return;
    }
    host_drive_t* drive = &host->drives[lun];
    host->last_event    = now;
    drive->stopped      = !start && !load_eject && drive->locked;
    if (load_eject) {
        drive->ejected    = !start;  // Ejected (or loaded again) by the host
        drive->locked     = false;
        drive->unlocked   = false;
        drive->was_in_use = false;
    }
}

void host_prevent_removal(host_state_t* host, uint8_t lun, bool prevent, uint32_t now) {
    if (lun >= HOST_MAX_DRIVES) {
        return;
    }
    host_drive_t* drive = &host->drives[lun];
    host->last_event    = now;
    drive->locked       = prevent;
    if (prevent) {
        drive->stopped = false;
    } else {
        drive->let_go = true;
    }
}

void host_read(host_state_t* host, uint8_t lun, bool at_start, uint32_t bytes, uint32_t now) {
    if (lun >= HOST_MAX_DRIVES) {
        return;
    }
    host_drive_t* drive = &host->drives[lun];
    host->last_event    = now;
    drive->stopped      = false;
    if (!drive->locked && !(at_start && bytes <= HOST_PROBE_BYTES)) {
        drive->unlocked = true;
    }
    host->sectors_read += bytes / 512;
}

void host_write(host_state_t* host, uint8_t lun, uint32_t bytes, uint32_t now) {
    if (lun >= HOST_MAX_DRIVES) {
        return;
    }
    host_drive_t* drive = &host->drives[lun];
    host->last_event    = now;
    host->last_write    = now;
    host->write_busy    = true;
    drive->stopped      = false;
    if (!drive->locked) {
        drive->unlocked = true;
    }
    host->sectors_written += bytes / 512;
}

void host_write_done(host_state_t* host, uint32_t now) {
    host->last_event = now;
    host->last_write = now;
    host->write_busy = false;
}

void host_failed(host_state_t* host, uint8_t lun) {
    if (lun < HOST_MAX_DRIVES) {
        host->drives[lun].failed = true;
    }
}

bool host_medium_present(host_state_t const* host, uint8_t lun) {
    return !host->closed && lun < HOST_MAX_DRIVES && !host->drives[lun].ejected;
}

bool host_drive_in_use(host_state_t const* host, uint8_t lun) {
    host_drive_t const* drive = &host->drives[lun];
    if (!drive->shared || drive->ejected) {
        return false;
    }
    return drive->locked || drive->unlocked || (drive->was_in_use && !drive->let_go);
}

host_drive_status_t host_drive_status(host_state_t const* host, uint8_t lun) {
    if (host->drives[lun].ejected) {
        return HOST_DRIVE_EJECTED;
    }
    if (!host_drive_in_use(host, lun)) {
        return HOST_DRIVE_NOT_IN_USE;
    }
    return host->connected ? HOST_DRIVE_IN_USE : HOST_DRIVE_NOT_EJECTED;
}

bool host_any_in_use(host_state_t const* host) {
    for (int lun = 0; lun < HOST_MAX_DRIVES; lun++) {
        if (host_drive_in_use(host, lun)) {
            return true;
        }
    }
    return false;
}

bool host_any_failed(host_state_t const* host) {
    for (int lun = 0; lun < HOST_MAX_DRIVES; lun++) {
        if (host->drives[lun].failed) {
            return true;
        }
    }
    return false;
}

bool host_is_writing(host_state_t const* host, uint32_t now) {
    if (!host->connected || host->sectors_written == 0) {
        return false;
    }
    return host->write_busy || within(now, host->last_write, HOST_WRITING_MS);
}

host_advice_t host_advice(host_state_t const* host, uint32_t now) {
    if (!host->attached) {
        return HOST_ADVICE_CONNECT;
    }
    bool in_use = host_any_in_use(host);
    if (host_is_writing(host, now) && (host->refused || !in_use)) {
        return HOST_ADVICE_WAIT_WRITING;
    }
    if (!in_use) {
        return HOST_ADVICE_SAFE;
    }
    if (host->asked) {
        return HOST_ADVICE_CONFIRM;
    }
    return host->connected ? HOST_ADVICE_IN_USE : HOST_ADVICE_LOST;
}

// The host ejected a drive or let go of the device. A stopped drive only counts together with a suspend: that is
// a safe removal of which the SET CONFIGURATION request was missed.
static bool host_is_done(host_state_t const* host) {
    if (host->released) {
        return true;
    }
    for (int lun = 0; lun < HOST_MAX_DRIVES; lun++) {
        host_drive_t const* drive = &host->drives[lun];
        if (drive->shared && (drive->ejected || (drive->stopped && !host->connected))) {
            return true;
        }
    }
    return false;
}

bool host_should_leave(host_state_t* host, bool leave_pressed, uint32_t now) {
    bool in_use  = host_any_in_use(host);
    bool writing = host_is_writing(host, now);

    if (!in_use || writing || !within(now, host->asked_at, HOST_CONFIRM_MS)) {
        host->asked = false;
    }
    if (!writing) {
        host->refused = false;
    }

    if (leave_pressed) {
        if (writing) {
            host->refused = true;  // Does not count as the first press
            return false;
        }
        if (!in_use || host->asked) {
            return true;
        }
        host->asked    = true;
        host->asked_at = now;
        return false;
    }

    return !in_use && host_is_done(host) && !within(now, host->last_event, HOST_SETTLE_MS);
}
