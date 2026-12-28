#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// TDLD playback, kept free of Flipper dependencies so it can be tested on a PC.
// The format is defined by FileControllerSink.cs and must behave exactly like
// TomodachiDrawer.Firmware/TomodachiDrawer.Firmware.c.

#define TDLD_VERSION     0x03
#define TDLD_HEADER_SIZE 6
#define TDLD_REPORT_SIZE 8

// How long a tap opcode holds and then releases the input.
#define TDLD_TAP_MS 25

typedef struct {
    // Reads the next byte of the file. Returns false at the end of the file.
    bool (*read)(void* ctx, uint8_t* byte);
    // Sends the report to the console. Returns false to stop playback.
    bool (*send)(void* ctx, const uint8_t* report);
    // Waits for the given time. Returns false to stop playback.
    bool (*delay)(void* ctx, uint32_t ms);
    void* ctx;
} TdldIo;

typedef enum {
    TdldResultDone, // reached the end marker (or the end of the file)
    TdldResultStopped, // send or delay asked to stop
    TdldResultCorrupt, // found a record that cannot be played
} TdldResult;

// Report layout: [Btn1, Btn2, DPad, LX, LY, RX, RY, Padding]
void tdld_report_reset(uint8_t* report);

bool tdld_header_valid(const uint8_t* header);

// Plays the records that follow the header. Does not send the initial neutral
// report and does not release inputs when it returns: the caller does both.
TdldResult tdld_play(const TdldIo* io, uint8_t* report);

#ifdef __cplusplus
}
#endif
