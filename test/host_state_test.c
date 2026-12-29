// Runs on a PC: make test
//
// The command sequences of Linux are those of sd.c, scsiglue.c, message.c and hub.c in Linux 7.3, of
// udiskslinuxdrive.c in udisks 2.12 and of eject.c in util-linux. Those of Windows are from the classpnp and
// fastfat driver samples of Microsoft, those of macOS from IOSCSIBlockCommandsDevice.cpp of Apple.

#include "host_state.h"
#include <assert.h>
#include <stdio.h>

#define SD  0
#define INT 1

static uint32_t     now;
static host_state_t host;

static void start(bool sd, bool internal) {
    host                    = (host_state_t){0};
    host.drives[SD].shared  = sd;
    host.drives[INT].shared = internal;
}

static void lock(uint8_t lun) {
    host_prevent_removal(&host, lun, true, now);
}

static void unlock(uint8_t lun) {
    host_prevent_removal(&host, lun, false, now);
}

static void read_from(uint8_t lun) {
    host_read(&host, lun, false, 4096, now);
}

static void write_to(uint8_t lun) {
    host_write(&host, lun, 4096, now);
    host_write_done(&host, now);
}

static bool leaves_within(uint32_t duration) {
    for (uint32_t end = now + duration; now != end; now += 50) {
        if (host_should_leave(&host, false, now)) {
            return true;
        }
    }
    return false;
}

static bool press(void) {
    return host_should_leave(&host, true, now);
}

static void expect_stay(host_advice_t advice) {
    assert(!leaves_within(3600000));
    assert(host_advice(&host, now) == advice);
}

static void expect_leave(void) {
    assert(!leaves_within(HOST_SETTLE_MS));
    assert(leaves_within(100));
}

// Linux: reads block 0 before it opens a drive, then opens it to look for partitions
static void linux_connect(void) {
    host_attached(&host, now);
    for (int lun = SD; lun <= INT; lun++) {
        if (host.drives[lun].shared) {
            host_read(&host, lun, true, lun == SD ? 512 : 4096, now);
            lock(lun);
            read_from(lun);
            unlock(lun);
        }
    }
}

static void linux_mount(uint8_t lun) {
    lock(lun);
    read_from(lun);
}

static void linux_unmount(uint8_t lun) {
    write_to(lun);
    unlock(lun);
}

static void linux_eject(uint8_t lun) {  // eject(1)
    lock(lun);
    host_prevent_removal(&host, lun, false, now);
    host_start_stop(&host, lun, true, false, now);
    host_start_stop(&host, lun, false, true, now);
    unlock(lun);
}

static void udisks_stop(uint8_t lun) {  // Up to the write to the "remove" file in sysfs
    for (int i = SD; i <= INT; i++) {
        if (host.drives[i].shared) {
            lock(i);
            unlock(i);
        }
    }
    lock(lun);
    host_start_stop(&host, lun, false, false, now);
    unlock(lun);
}

static void windows_connect(void) {
    host_attached(&host, now);
    read_from(SD);
    read_from(INT);
}

static void windows_write(uint8_t lun) {  // Marks the volume dirty, writes, marks it clean
    lock(lun);
    write_to(lun);
    now += 8000;
    write_to(lun);
    unlock(lun);
}

static void windows_eject(uint8_t lun) {  // macOS sends the same
    unlock(lun);
    host_start_stop(&host, lun, false, true, now);
}

static void suspend(void) {
    host_suspended(&host, true, now);
}

// 1. udisksctl unmount and power-off of the SD card, the internal storage was never mounted
static void test_power_off(void) {
    start(true, true);
    linux_connect();
    linux_mount(SD);
    expect_stay(HOST_ADVICE_IN_USE);
    linux_unmount(SD);
    now += 1000;
    udisks_stop(SD);
    host_released(&host, now);
    suspend();
    expect_leave();

    // The same if the app only gets to see the suspend
    start(true, true);
    linux_connect();
    udisks_stop(SD);
    expect_stay(HOST_ADVICE_SAFE);
    suspend();
    expect_leave();

    // The host only lets go of the device (write to "remove" in sysfs)
    start(true, true);
    linux_connect();
    host_released(&host, now);
    expect_leave();

    // The host lets go of the device, but connects again right away
    start(true, true);
    linux_connect();
    host_released(&host, now);
    now += 1000;
    linux_connect();
    expect_stay(HOST_ADVICE_SAFE);

    // Removed by force while mounted
    start(true, true);
    linux_connect();
    linux_mount(SD);
    host_released(&host, now);
    suspend();
    expect_stay(HOST_ADVICE_LOST);
}

// 2. udisksctl unmount alone
static void test_unmount(void) {
    start(true, true);
    linux_connect();
    linux_mount(SD);
    linux_mount(INT);
    linux_unmount(SD);
    expect_stay(HOST_ADVICE_IN_USE);
    linux_unmount(INT);
    now += 20;
    assert(host_advice(&host, now) == HOST_ADVICE_WAIT_WRITING);  // No drive in use, but written a moment ago
    expect_stay(HOST_ADVICE_SAFE);
    linux_mount(SD);
    expect_stay(HOST_ADVICE_IN_USE);
    linux_unmount(SD);
    now += HOST_WRITING_MS;
    assert(press());
}

// 3. Eject by Linux
static void test_linux_eject(void) {
    // The other drive is not mounted
    start(true, true);
    linux_connect();
    linux_mount(SD);
    linux_unmount(SD);
    linux_eject(SD);
    assert(!host_medium_present(&host, SD) && host_medium_present(&host, INT));
    expect_leave();

    // The other drive is mounted: stay until it is unmounted, and ask before leaving
    start(true, true);
    linux_connect();
    linux_mount(SD);
    linux_mount(INT);
    linux_unmount(SD);
    linux_eject(SD);
    assert(!host_drive_in_use(&host, SD) && host_drive_in_use(&host, INT));
    expect_stay(HOST_ADVICE_IN_USE);
    assert(!press());
    linux_unmount(INT);
    expect_leave();

    // Only one drive is shared
    start(false, true);
    linux_connect();
    linux_eject(INT);
    expect_leave();

    // Loaded again (eject -t) and mounted
    start(true, true);
    linux_connect();
    linux_eject(SD);
    now += 1000;
    host_start_stop(&host, SD, true, true, now);
    linux_mount(SD);
    assert(host_medium_present(&host, SD));
    expect_stay(HOST_ADVICE_IN_USE);
}

// 3. Eject by Windows, which locks a drive only while the volume is dirty. A clean volume is still mounted.
static void test_windows_eject(void) {
    // Written before the eject of the other drive
    start(true, true);
    windows_connect();
    windows_write(SD);
    expect_stay(HOST_ADVICE_IN_USE);
    assert(!press());
    windows_eject(INT);
    expect_stay(HOST_ADVICE_IN_USE);
    windows_eject(SD);
    expect_leave();

    // Written after the eject of the other drive, in bursts
    start(true, true);
    windows_connect();
    windows_eject(SD);
    for (int i = 0; i < 3; i++) {
        windows_write(INT);
        expect_stay(HOST_ADVICE_IN_USE);
    }
    windows_eject(INT);
    expect_leave();

    // A single drive
    start(true, false);
    windows_connect();
    windows_write(SD);
    now += 10000;
    assert(!press());
    assert(host_drive_status(&host, SD) == HOST_DRIVE_IN_USE);
}

// 3. Eject by macOS, which locks a drive until it ejects it
static void test_macos_eject(void) {
    start(true, true);
    host_attached(&host, now);
    linux_mount(SD);
    linux_mount(INT);
    windows_eject(SD);
    expect_stay(HOST_ADVICE_IN_USE);
    windows_eject(INT);
    expect_leave();
}

// 4. The computer goes to sleep
static void test_sleep(void) {
    // Linux sends nothing to the drives
    start(true, true);
    linux_connect();
    linux_mount(SD);
    write_to(SD);
    suspend();
    expect_stay(HOST_ADVICE_LOST);
    assert(host_drive_status(&host, SD) == HOST_DRIVE_NOT_EJECTED);
    assert(host_drive_status(&host, INT) == HOST_DRIVE_NOT_IN_USE);
    host_suspended(&host, false, now);
    expect_stay(HOST_ADVICE_IN_USE);
    assert(host_drive_status(&host, SD) == HOST_DRIVE_IN_USE);

    // It wakes up with a bus reset, and does not lock the mounted drive again
    suspend();
    host_attached(&host, now);
    expect_stay(HOST_ADVICE_IN_USE);
    linux_unmount(SD);
    linux_eject(SD);
    expect_leave();

    // Nothing is mounted: may be mounted again after the sleep
    start(true, true);
    linux_connect();
    suspend();
    expect_stay(HOST_ADVICE_SAFE);

    // Windows stops the mounted drives
    start(true, true);
    windows_connect();
    windows_write(SD);
    host_start_stop(&host, SD, false, false, now);
    host_start_stop(&host, INT, false, false, now);
    suspend();
    expect_stay(HOST_ADVICE_LOST);

    // A drive that is not locked is stopped: no sign of a safe removal
    start(true, false);
    host_attached(&host, now);
    host_start_stop(&host, SD, false, false, now);
    suspend();
    expect_stay(HOST_ADVICE_SAFE);

    // macOS stops the drives too, while they are locked
    start(true, true);
    host_attached(&host, now);
    linux_mount(SD);
    linux_mount(INT);
    host_start_stop(&host, SD, false, false, now);
    host_start_stop(&host, INT, false, false, now);
    suspend();
    expect_stay(HOST_ADVICE_LOST);

    // One drive was ejected before the sleep, the other is mounted
    start(true, true);
    linux_connect();
    linux_mount(INT);
    linux_eject(SD);
    suspend();
    expect_stay(HOST_ADVICE_LOST);
}

// 4. The computer hibernates with both drives mounted
static void test_hibernate(void) {
    start(true, true);
    linux_connect();
    linux_mount(SD);
    linux_mount(INT);
    suspend();
    now += 60000;
    linux_connect();  // By the kernel that loads the image
    suspend();
    host_attached(&host, now);  // By the kernel that was hibernated
    expect_stay(HOST_ADVICE_IN_USE);
    assert(!press());
    linux_unmount(SD);
    linux_eject(SD);
    expect_stay(HOST_ADVICE_IN_USE);
    linux_unmount(INT);  // Without a lock before it, so this looks like Windows: only an eject counts
    expect_stay(HOST_ADVICE_IN_USE);
    linux_eject(INT);
    expect_leave();
}

// 5. The cable is pulled, which looks like a sleep
static void test_cable(void) {
    start(true, true);
    linux_connect();
    suspend();
    expect_stay(HOST_ADVICE_SAFE);
    assert(press());

    start(true, true);
    linux_connect();
    linux_mount(SD);
    write_to(SD);
    suspend();
    assert(!press());
    assert(host_advice(&host, now) == HOST_ADVICE_CONFIRM);
    assert(press());

    // Plugged in again, the computer unmounted the drive in the meantime
    start(true, true);
    linux_connect();
    linux_mount(SD);
    suspend();
    now += 10000;
    linux_connect();
    expect_stay(HOST_ADVICE_SAFE);
}

// 6. Never connected
static void test_no_host(void) {
    start(true, true);
    expect_stay(HOST_ADVICE_CONNECT);
    assert(press());

    // A bus that is suspended or resumed without a host
    start(true, true);
    suspend();
    expect_stay(HOST_ADVICE_CONNECT);
}

static void test_second_press(void) {
    start(true, true);
    linux_connect();
    linux_mount(SD);
    assert(!press());
    assert(host_advice(&host, now) == HOST_ADVICE_CONFIRM);
    now += 1000;
    assert(!host_should_leave(&host, false, now));
    assert(press());

    // The second press comes too late
    start(true, true);
    linux_connect();
    linux_mount(SD);
    assert(!press());
    now += HOST_CONFIRM_MS;
    assert(!host_should_leave(&host, false, now));
    assert(host_advice(&host, now) == HOST_ADVICE_IN_USE);
    assert(!press());
}

// No number of presses leaves while the host is writing
static void test_writing(void) {
    start(true, true);
    linux_connect();
    linux_mount(SD);
    for (int i = 0; i < 100; i++) {
        host_write(&host, SD, 8192, now + 10);  // The USB task may be ahead of the main task
        assert(!press());
        assert(host_advice(&host, now) == HOST_ADVICE_WAIT_WRITING);
        now += 200;
    }
    assert(host.sectors_written == 1600);

    // A slow drive: the next part of the command comes much later
    for (int i = 0; i < 10; i++) {
        host_write(&host, SD, 4096, now);
        now += 5000;
        assert(!press());
        assert(host_advice(&host, now) == HOST_ADVICE_WAIT_WRITING);
    }

    // The presses during the write do not count as the first press
    host_write_done(&host, now);
    now += HOST_WRITING_MS - 1;
    assert(!press());
    now += 1;
    assert(!press());
    assert(host_advice(&host, now) == HOST_ADVICE_CONFIRM);
    assert(press());

    // A write after the first press: ask again
    start(true, true);
    linux_connect();
    linux_mount(SD);
    assert(!press());
    write_to(SD);
    assert(!host_should_leave(&host, false, now));
    now += HOST_WRITING_MS;
    assert(!press());
    assert(press());

    // The write command is never completed, because of a bus reset or a sleep
    for (int i = 0; i < 2; i++) {
        start(true, true);
        linux_connect();
        linux_mount(SD);
        host_write(&host, SD, 4096, now);
        if (i == 0) {
            host_attached(&host, now);
        } else {
            suspend();
            host_suspended(&host, false, now);
        }
        now += HOST_WRITING_MS;
        assert(!press());
        assert(host_advice(&host, now) == HOST_ADVICE_CONFIRM);
    }

    // The computer goes away in the middle of a write
    start(true, true);
    linux_connect();
    linux_mount(SD);
    host_write(&host, SD, 4096, now);
    suspend();
    assert(!press());
    assert(press());
}

// A failed write is not forgotten after the eject
static void test_failure(void) {
    start(true, true);
    linux_connect();
    linux_mount(SD);
    assert(!host_any_failed(&host));
    linux_unmount(SD);
    host_failed(&host, SD);
    linux_eject(SD);
    expect_leave();
    assert(host_any_failed(&host));
}

int main(void) {
    static void (*const tests[])(void) = {
        test_power_off, test_unmount, test_linux_eject, test_windows_eject, test_macos_eject,  test_sleep,
        test_hibernate, test_failure, test_cable,       test_no_host,       test_second_press, test_writing,
    };
    // Also with a clock that wraps around during the test
    uint32_t const starts[] = {0, 1000, UINT32_MAX - 4000, UINT32_MAX - 3601000};
    for (unsigned i = 0; i < sizeof(starts) / sizeof(starts[0]); i++) {
        for (unsigned j = 0; j < sizeof(tests) / sizeof(tests[0]); j++) {
            now = starts[i];
            tests[j]();
        }
    }
    printf("host_state: all tests passed\n");
    return 0;
}
