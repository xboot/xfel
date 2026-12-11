#ifndef F101_FACTORY_PROTOCOL_H
#define F101_FACTORY_PROTOCOL_H

#include <stdint.h>

#define F101_FACTORY_MAGIC          0x31544346u /* "FCT1" */
#define F101_FACTORY_VERSION        2u
#define F101_FACTORY_WORKER_LOAD    0x00020000u
#define F101_FACTORY_WORKER_MAX     0x0000f000u
#define F101_FACTORY_STAGE_ADDRESS  0x40000000u
#define F101_FACTORY_PLAIN_ADDRESS  0x40020000u
#define F101_FACTORY_COMMAND_ADDRESS 0x40010000u
#define F101_FACTORY_STATUS_ADDRESS 0x40010040u
#define F101_FACTORY_VERIFY_ADDRESS 0x40010080u
#define F101_FACTORY_VERIFY_CHUNK   0x00008000u
#define F101_FACTORY_CHUNK          0x00010000u
#define F101_FACTORY_APP_COMMIT     0x00000200u

enum f101_factory_op {
    F101_FACTORY_PING = 0,
    F101_FACTORY_WRITE = 1,
    F101_FACTORY_ERASE = 2,
    F101_FACTORY_FINALIZE = 3,
};

enum f101_factory_partition {
    F101_FACTORY_APP = 0,
    F101_FACTORY_SCRIPT = 1,
    F101_FACTORY_KV = 2,
    F101_FACTORY_LITTLEFS = 3,
    F101_FACTORY_BOOTLOADER = 4,
    F101_FACTORY_UPGRADE = 5,
};

enum f101_factory_flag {
    F101_FACTORY_ERASE_FIRST = 1u << 0,
    F101_FACTORY_VALIDATE_IMAGE = 1u << 1,
    F101_FACTORY_COMPRESSED = 1u << 2,
};

enum f101_factory_state {
    F101_FACTORY_RUNNING = 1,
    F101_FACTORY_DONE = 2,
};

enum f101_factory_result {
    F101_FACTORY_OK = 0,
    F101_FACTORY_BAD_COMMAND = 1,
    F101_FACTORY_BAD_RANGE = 2,
    F101_FACTORY_BAD_IMAGE = 3,
    F101_FACTORY_FLASH_ERROR = 4,
    F101_FACTORY_VERIFY_FAILED = 5,
    F101_FACTORY_BUSY = 6,
    F101_FACTORY_UNSUPPORTED = 7,
};

enum f101_factory_error {
    F101_FACTORY_ERROR_NONE = 0,
    F101_FACTORY_ERROR_INIT = 1,
    F101_FACTORY_ERROR_ERASE = 2,
    F101_FACTORY_ERROR_PROGRAM = 3,
    F101_FACTORY_ERROR_READBACK = 4,
    F101_FACTORY_ERROR_COMMIT = 5,
    F101_FACTORY_ERROR_DECOMPRESS = 6,
};

struct f101_factory_command {
    uint32_t magic;
    uint8_t version;
    uint8_t op;
    uint8_t partition;
    uint8_t flags;
    uint32_t sequence;
    uint32_t offset;
    uint32_t length;
    uint32_t crc32;
    uint32_t aux;
    uint32_t reserved;
} __attribute__((packed));

struct f101_factory_status {
    uint32_t magic;
    uint8_t version;
    uint8_t state;
    uint8_t result;
    uint8_t reserved0;
    uint32_t sequence;
    uint32_t offset;
    uint32_t length;
    uint32_t crc32;
    uint32_t error;
    uint32_t reserved1;
} __attribute__((packed));

_Static_assert(sizeof(struct f101_factory_command) == 32, "factory command ABI");
_Static_assert(sizeof(struct f101_factory_status) == 32, "factory status ABI");

#endif
