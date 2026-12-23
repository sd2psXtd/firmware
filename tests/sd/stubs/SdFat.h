#pragma once

/* Just enough of SdFat to build sd.cpp: an empty filesystem on top of the real
 * card driver. */

#include <string.h>

#include "SdCard/SdSpiCard.h"

struct FsVolume {
    enum class FsInitError { CorruptPartitionTable = 1 };
};

struct File {
    bool isOpen() const { return false; }
    bool open(const char *, int) { return false; }
    bool openNext(File *, int) { return false; }
    bool sync() { return true; }
    bool close() { return true; }
    void flush() {}
    int read(void *, size_t) { return -1; }
    size_t write(const void *, size_t) { return 0; }
    bool seekSet(uint64_t) { return false; }
    bool seekCur(int64_t) { return false; }
    bool seekEnd(int64_t) { return false; }
    uint64_t fileSize() const { return 0; }
    uint64_t curPosition() const { return 0; }
    size_t getName(char *, size_t) { return 0; }
    bool isFile() const { return false; }
    bool isDir() const { return false; }
    bool isDirectory() const { return false; }
    bool isReadable() const { return false; }
    bool isWritable() const { return false; }
    bool getAccessDateTime(uint16_t *, uint16_t *) { return false; }
    bool getCreateDateTime(uint16_t *, uint16_t *) { return false; }
    bool getModifyDateTime(uint16_t *, uint16_t *) { return false; }
};

class SdFat {
public:
    bool begin(SdSpiConfig config) { return m_card.begin(config); }
    bool volumeBegin() { return true; }
    void end() {}
    DedicatedSpiCard *card() { return &m_card; }
    uint8_t sdErrorCode() { return m_card.errorCode(); }
    uint8_t sdErrorData() { return m_card.errorData(); }
    uint8_t initErrorCode() { return 0; }
    bool exists(const char *) { return false; }
    bool mkdir(const char *) { return false; }
    bool rmdir(const char *) { return false; }
    bool rename(const char *, const char *) { return false; }
    bool remove(const char *) { return false; }

private:
    DedicatedSpiCard m_card;
};
