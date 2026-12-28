#include "tdld_player.h"

#include <stddef.h>

#define BTN_Y       0x0001
#define BTN_B       0x0002
#define BTN_A       0x0004
#define BTN_X       0x0008
#define BTN_L       0x0010
#define BTN_R       0x0020
#define BTN_ZL      0x0040
#define BTN_ZR      0x0080
#define BTN_MINUS   0x0101
#define BTN_PLUS    0x0102
#define BTN_LCLICK  0x0104
#define BTN_RCLICK  0x0108
#define BTN_HOME    0x0110
#define BTN_CAPTURE 0x0120

#define DPAD_NEUTRAL 8
#define STICK_CENTER 128

#define REPORT_DPAD   2
#define REPORT_STICKS 3

// Opcodes live in the upper nibble of a record.
#define OPCODE_INVALID        0x0 // end of file
#define OPCODE_PRESS_BUTTON   0x1
#define OPCODE_RELEASE_BUTTON 0x2
#define OPCODE_PRESS_DPAD     0x3
#define OPCODE_RELEASE_DPAD   0x4
#define OPCODE_RELEASE_ALL    0x5
#define OPCODE_DELAY          0x6 // 2 bytes, 12 bit milliseconds
#define OPCODE_SET_STICK      0x7 // 2 bytes, nibble is the axis
#define OPCODE_TAP_BUTTON     0x8
#define OPCODE_TAP_DPAD       0x9
#define OPCODE_REPEAT_LAST_1  0xE // repeat the last 1 byte record, 4 bit count
#define OPCODE_REPEAT_LAST_2  0xF // 2 bytes, 12 bit count

// Maps the Button enum of the desktop app (A=0, B=1, X=2, Y=3, ...) to report bits.
static const uint16_t button_map[] = {
    BTN_A,
    BTN_B,
    BTN_X,
    BTN_Y,
    BTN_L,
    BTN_R,
    BTN_ZL,
    BTN_ZR,
    BTN_MINUS,
    BTN_PLUS,
    BTN_LCLICK,
    BTN_RCLICK,
    BTN_HOME,
    BTN_CAPTURE,
};

#define BUTTON_COUNT (sizeof(button_map) / sizeof(button_map[0]))

void tdld_report_reset(uint8_t* report) {
    report[0] = 0;
    report[1] = 0;
    report[REPORT_DPAD] = DPAD_NEUTRAL;
    report[3] = STICK_CENTER;
    report[4] = STICK_CENTER;
    report[5] = STICK_CENTER;
    report[6] = STICK_CENTER;
    report[7] = 0;
}

bool tdld_header_valid(const uint8_t* header) {
    return header[0] == 'T' && header[1] == 'D' && header[2] == 'L' && header[3] == 'D' &&
           header[4] == TDLD_VERSION;
}

static TdldResult send(const TdldIo* io, const uint8_t* report) {
    return io->send(io->ctx, report) ? TdldResultDone : TdldResultStopped;
}

// Sends the report with the input held, then with it released.
static TdldResult tap(const TdldIo* io, uint8_t* report, uint8_t index, uint8_t held, uint8_t idle) {
    report[index] = held;
    if(!io->send(io->ctx, report)) return TdldResultStopped;
    if(!io->delay(io->ctx, TDLD_TAP_MS)) return TdldResultStopped;
    report[index] = idle;
    if(!io->send(io->ctx, report)) return TdldResultStopped;
    if(!io->delay(io->ctx, TDLD_TAP_MS)) return TdldResultStopped;
    return TdldResultDone;
}

// Runs a 1 byte record. Only these records can be repeated.
static TdldResult run_single_byte_record(const TdldIo* io, uint8_t* report, uint8_t record) {
    uint8_t opcode = record >> 4;
    uint8_t nibble = record & 0x0F;

    switch(opcode) {
    case OPCODE_PRESS_BUTTON:
    case OPCODE_RELEASE_BUTTON:
    case OPCODE_TAP_BUTTON: {
        if(nibble >= BUTTON_COUNT) return TdldResultCorrupt;
        uint8_t index = button_map[nibble] >> 8;
        uint8_t mask = button_map[nibble] & 0xFF;
        if(opcode == OPCODE_PRESS_BUTTON) {
            report[index] |= mask;
            return send(io, report);
        }
        if(opcode == OPCODE_RELEASE_BUTTON) {
            report[index] &= (uint8_t)~mask;
            return send(io, report);
        }
        return tap(io, report, index, report[index] | mask, report[index] & (uint8_t)~mask);
    }
    case OPCODE_PRESS_DPAD:
        report[REPORT_DPAD] = nibble;
        return send(io, report);
    case OPCODE_RELEASE_DPAD:
        report[REPORT_DPAD] = DPAD_NEUTRAL;
        return send(io, report);
    case OPCODE_RELEASE_ALL:
        tdld_report_reset(report);
        return send(io, report);
    case OPCODE_TAP_DPAD:
        return tap(io, report, REPORT_DPAD, nibble, DPAD_NEUTRAL);
    default:
        return TdldResultCorrupt;
    }
}

TdldResult tdld_play(const TdldIo* io, uint8_t* report) {
    // 0 is not a valid record, so a repeat with nothing before it is reported as corrupt.
    uint8_t last_single_byte_record = 0;

    while(true) {
        uint8_t record;
        if(!io->read(io->ctx, &record)) return TdldResultDone;

        uint8_t opcode = record >> 4;
        uint8_t nibble = record & 0x0F;

        if(opcode == OPCODE_INVALID) return TdldResultDone;

        if(opcode == OPCODE_DELAY || opcode == OPCODE_SET_STICK ||
           opcode == OPCODE_REPEAT_LAST_2) {
            uint8_t data;
            if(!io->read(io->ctx, &data)) return TdldResultCorrupt;

            if(opcode == OPCODE_DELAY) {
                if(!io->delay(io->ctx, ((uint32_t)nibble << 8) | data)) return TdldResultStopped;
                continue;
            }
            if(opcode == OPCODE_SET_STICK) {
                if(nibble > 3) return TdldResultCorrupt;
                report[REPORT_STICKS + nibble] = data;
                if(!io->send(io->ctx, report)) return TdldResultStopped;
                continue;
            }
            uint32_t count = ((uint32_t)nibble << 8) | data;
            for(uint32_t i = 0; i < count; i++) {
                TdldResult result = run_single_byte_record(io, report, last_single_byte_record);
                if(result != TdldResultDone) return result;
            }
            continue;
        }

        if(opcode == OPCODE_REPEAT_LAST_1) {
            for(uint8_t i = 0; i < nibble; i++) {
                TdldResult result = run_single_byte_record(io, report, last_single_byte_record);
                if(result != TdldResultDone) return result;
            }
            continue;
        }

        TdldResult result = run_single_byte_record(io, report, record);
        if(result != TdldResultDone) return result;
        last_single_byte_record = record;
    }
}
