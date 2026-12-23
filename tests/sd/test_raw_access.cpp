/* Raw sector reads near the end of the card, through sd.cpp and SdFat's card
 * driver. No multiple block read may reach the last 4 KiB (#139). */

#include <stdio.h>
#include <stdlib.h>

#include "sim_card.h"

extern "C" {
#include "sd.h"
}

SimCard sim_card;

extern "C" void fatal(int, const char *, ...) { abort(); }

static void expect_read(uint32_t sector) {
    uint8_t buf[512];
    assert(sd_read_sector(sector, buf));
    for (size_t i = 0; i < sizeof(buf); ++i)
        assert(buf[i] == SimCard::data(sector, i));
}

static void expect_events(const std::vector<SimEvent> &expected) {
    if (sim_card.events != expected) {
        for (const SimEvent &event : sim_card.events)
            fprintf(stderr, "  CMD%d sector %lu\n", event.cmd, static_cast<unsigned long>(event.sector));
        assert(!"unexpected commands");
    }
    sim_card.events.clear();
}

int main() {
    // The capacity of the card in #139.
    const uint32_t end = 488554496;
    const uint32_t tail = end - 8;
    uint8_t buf[512];

    sim_card.sectors = end;
    sd_init(true);
    assert(!sd_read_sector(0, buf));  // the filesystem still owns the card
    assert(sd_unmount());
    assert(sd_sector_count() == end);
    sim_card.events.clear();

    // Linux reads the end of a disk one sector at a time.
    for (uint32_t sector = end - 32; sector < end; ++sector)
        expect_read(sector);
    std::vector<SimEvent> expected = {{18, end - 32}, {12, tail}};
    for (uint32_t sector = tail; sector < end; ++sector)
        expected.push_back({17, sector});
    expect_events(expected);

    // Seeking away from the end streams again, and the stream stays open.
    expect_read(end - 264);
    expect_read(end - 263);
    expect_events({{18, end - 264}});

    // Jumping into the tail closes that stream first.
    expect_read(end - 1);
    expect_events({{12, end - 262}, {17, end - 1}});

    // The sector just before the tail is still streamed.
    expect_read(tail - 1);
    expect_read(tail);
    expect_events({{18, tail - 1}, {12, tail}, {17, tail}});

    assert(!sd_read_sector(end, buf));
    expect_events({});

    assert(sd_remount());
    assert(!sd_read_sector(0, buf));
    expect_events({});

    puts("Raw SD access tests passed");
    return 0;
}
