#include "bedrest_protocol.h"

#include <string.h>

/** Argument-less commands, ported from bedrest.js commandList. */
static const bedrest_fixed_cmd_t FIXED_COMMANDS[] = {
    { "antisnore",          { 0x55, 0x16, 0x43 }, 3 },
    { "flat",               { 0x55, 0x05, 0x50 }, 3 },
    { "footdown",           { 0x55, 0x04, 0x51 }, 3 },
    { "footup",             { 0x55, 0x02, 0x57 }, 3 },
    { "headdown",           { 0x55, 0x03, 0x56 }, 3 },
    { "headup",             { 0x55, 0x01, 0x54 }, 3 },
    { "memrecall1",         { 0x55, 0x11, 0x00 }, 3 },
    { "memrecall2",         { 0x55, 0x12, 0x00 }, 3 },
    { "memrecall3",         { 0x55, 0x13, 0x00 }, 3 },
    { "memrecall4",         { 0x55, 0x14, 0x00 }, 3 },
    { "memsave1",           { 0x55, 0x21, 0x00 }, 3 },
    { "memsave2",           { 0x55, 0x22, 0x00 }, 3 },
    { "memsave3",           { 0x55, 0x23, 0x00 }, 3 },
    { "memsave4",           { 0x55, 0x24, 0x00 }, 3 },
    { "massagefootdown",    { 0x55, 0x34, 0x61 }, 3 },
    { "massagefootup",      { 0x55, 0x32, 0x67 }, 3 },
    { "massageheaddown",    { 0x55, 0x33, 0x66 }, 3 },
    { "massageheadup",      { 0x55, 0x31, 0x64 }, 3 },
    { "stopmotion",         { 0x55, 0xFF, 0xAA }, 3 },
    { "stoptimer",          { 0x55, 0x00, 0x01 }, 3 },
    { "lighttoggle",        { 0x55, 0x5B, 0x00, 0x0E }, 4 },
    { "zerog",              { 0x55, 0x15, 0x40 }, 3 },
    { "stopmassage",        { 0x55, 0x35, 0x60 }, 3 },
};

static const size_t FIXED_COMMAND_COUNT = sizeof(FIXED_COMMANDS) / sizeof(FIXED_COMMANDS[0]);

/** Parameterized commands, ported from bedrest.js commandListWithArgs. */
static const bedrest_arg_cmd_t ARG_COMMANDS[] = {
    { "headposition",   0,    0x64,   2, 1, { 0x55, 0x51, 0x00, 0x00 }, 4 },
    { "footposition",   0,    0x64,   2, 1, { 0x55, 0x52, 0x00, 0x00 }, 4 },
    { "headmassage",    0,    0x0a,   2, 1, { 0x55, 0x53, 0x00, 0x00 }, 4 },
    { "footmassage",    0,    0x0a,   2, 1, { 0x55, 0x54, 0x00, 0x00 }, 4 },
    { "lightbrightness", 0,   0x7c,   2, 1, { 0x55, 0x5A, 0x00, 0x00 }, 4 },
    { "lighttimer",     0,    0xFFFF, 2, 2, { 0x55, 0x5F, 0x00, 0x00 }, 4 },
    /* Full-body massage intensity L (0-10): wire frame is 55 40 <L> (the
     * cmd byte 0x40 is fixed; the intensity rides in the data slot). L=0
     * cancels a running program, which is why min is 0. Values 1-4 double as
     * the legacy bedrest.js program presets — see bedrest_protocol.h. */
    { "fullbodymassage", 0,    0x0a,   2, 1, { 0x55, 0x40, 0x00, 0x00 },  4 },
};

static const size_t ARG_COMMAND_COUNT = sizeof(ARG_COMMANDS) / sizeof(ARG_COMMANDS[0]);

size_t bedrest_encode_fixed(const char *name, uint8_t *out, size_t out_size) {
    if (name == NULL || out == NULL) {
        return 0;
    }
    /* Parameterized commands win on name collision: a command that exists in
     * both tables must be encoded with its argument, never as a bare fixed
     * frame (fullbodymassage vs. the legacy stoptimer 55 00 <preset> entry). */
    for (size_t i = 0; i < ARG_COMMAND_COUNT; i++) {
        if (strcmp(ARG_COMMANDS[i].name, name) == 0) {
            return 0;
        }
    }
    for (size_t i = 0; i < FIXED_COMMAND_COUNT; i++) {
        if (strcmp(FIXED_COMMANDS[i].name, name) == 0) {
            if (out_size < FIXED_COMMANDS[i].len) {
                return 0;
            }
            memcpy(out, FIXED_COMMANDS[i].data, FIXED_COMMANDS[i].len);
            return FIXED_COMMANDS[i].len;
        }
    }
    return 0;
}

size_t bedrest_encode_arg(const char *name, uint32_t value, uint8_t *out, size_t out_size) {
    if (name == NULL || out == NULL) {
        return 0;
    }
    for (size_t i = 0; i < ARG_COMMAND_COUNT; i++) {
        const bedrest_arg_cmd_t *cmd = &ARG_COMMANDS[i];
        if (strcmp(cmd->name, name) != 0) {
            continue;
        }
        if (value < cmd->min || value > cmd->max) {
            return 0;
        }
        if (out_size < cmd->len) {
            return 0;
        }
        memcpy(out, cmd->command, cmd->len);
        if (cmd->arg_len == 1) {
            out[cmd->arg_pos] = (uint8_t)(value & 0xFF);
        } else {
            out[cmd->arg_pos] = (uint8_t)((value >> 8) & 0xFF);
            out[cmd->arg_pos + 1] = (uint8_t)(value & 0xFF);
        }
        /* Checksum: XOR of all bytes except the trailing checksum byte.
         * Only for single-byte args — lighttimer's 2-byte arg fills the
         * packet, matching bedrest.js which skips checksums then. */
        if (cmd->arg_len == 1) {
            uint8_t sum = 0;
            for (size_t b = 0; b < cmd->len - 1; b++) {
                sum ^= out[b];
            }
            out[cmd->len - 1] = sum;
        }
        return cmd->len;
    }
    return 0;
}

size_t bedrest_arg_cmd_count(void) {
    return ARG_COMMAND_COUNT;
}

const bedrest_arg_cmd_t *bedrest_arg_cmd_at(size_t idx) {
    if (idx >= ARG_COMMAND_COUNT) {
        return NULL;
    }
    return &ARG_COMMANDS[idx];
}