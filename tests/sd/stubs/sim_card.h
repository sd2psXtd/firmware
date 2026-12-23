#pragma once

/* An SDHC card on the SPI bus, as far as SdFat's card driver needs one:
 * initialisation, the CSD, and single and multiple block reads. It records the
 * read commands so a test can see where each stream started and stopped. */

#include <assert.h>
#include <stdint.h>

#include <deque>
#include <vector>

#include "SpiDriver/SdSpiDriver.h"

struct SimEvent {
    int cmd;
    uint32_t sector;  // CMD17/CMD18: requested; CMD12: next in the stream
    bool operator==(const SimEvent &other) const { return cmd == other.cmd && sector == other.sector; }
};

class SimCard : public SdSpiBaseClass {
public:
    static uint8_t data(uint32_t sector, size_t offset) {
        return static_cast<uint8_t>(sector * 31 + (sector >> 8) + offset);
    }

    uint32_t sectors = 0;  // a multiple of 1024, as CSD version 2 requires
    std::vector<SimEvent> events;

    void setRX(int) {}
    void setTX(int) {}
    void setSCK(int) {}
    void setCS(int) {}

    void begin(SdSpiConfig) override {}

    uint8_t receive() override {
        // A multiple block read carries on until the host stops it.
        if (reply.empty() && streaming)
            queue_sector(next++);
        if (reply.empty())
            return 0xFF;
        uint8_t byte = reply.front();
        reply.pop_front();
        return byte;
    }

    uint8_t receive(uint8_t *buf, size_t count) override {
        while (count--)
            *buf++ = receive();
        return 0;
    }

    void send(uint8_t byte) override {
        if (frame.empty() && (byte & 0xC0) != 0x40)
            return;  // clocks between commands
        frame.push_back(byte);
        if (frame.size() == 6) {
            command();
            frame.clear();
        }
    }

    void send(const uint8_t *buf, size_t count) override {
        while (count--)
            send(*buf++);
    }

private:
    std::deque<uint8_t> reply;
    std::vector<uint8_t> frame;
    bool streaming = false;
    uint32_t next = 0;

    void queue_block(const uint8_t *block, size_t size) {
        reply.push_back(0xFE);
        reply.insert(reply.end(), block, block + size);
        reply.insert(reply.end(), 2, 0);  // CRC, unchecked
    }

    void queue_sector(uint32_t sector) {
        assert(sector < sectors);
        uint8_t block[512];
        for (size_t i = 0; i < sizeof(block); ++i)
            block[i] = data(sector, i);
        queue_block(block, sizeof(block));
    }

    void command() {
        const int cmd = frame[0] & 0x3F;
        const uint32_t arg = static_cast<uint32_t>(frame[1]) << 24 | static_cast<uint32_t>(frame[2]) << 16 |
                             static_cast<uint32_t>(frame[3]) << 8 | frame[4];
        // The driver discards one byte before it looks for the response.
        reply = {0xFF};
        switch (cmd) {
            case 0: reply.push_back(0x01); break;
            case 8: reply.insert(reply.end(), {0x01, 0x00, 0x00, 0x01, 0xAA}); break;
            case 55:
            case 41: reply.push_back(0x00); break;
            case 58: reply.insert(reply.end(), {0x00, 0xC0, 0xFF, 0x80, 0x00}); break;
            case 9: {
                const uint32_t c_size = sectors / 1024 - 1;
                uint8_t csd[16] = {0x40};
                csd[7] = (c_size >> 16) & 0x3F;
                csd[8] = c_size >> 8;
                csd[9] = c_size;
                reply.push_back(0x00);
                queue_block(csd, sizeof(csd));
                break;
            }
            case 12:
                assert(streaming);
                streaming = false;
                events.push_back({cmd, next});
                reply.push_back(0x00);
                break;
            case 17:
                assert(!streaming);
                events.push_back({cmd, arg});
                reply.push_back(0x00);
                queue_sector(arg);
                break;
            case 18:
                assert(!streaming);
                events.push_back({cmd, arg});
                reply.push_back(0x00);
                streaming = true;
                next = arg;
                break;
            default: assert(!"unexpected command");
        }
    }
};

extern SimCard sim_card;
