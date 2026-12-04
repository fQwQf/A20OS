#ifndef A20_UAPI_LINUX_FSVERITY_H
#define A20_UAPI_LINUX_FSVERITY_H

#define A20_FS_IOC_ENABLE_VERITY        0x40806685u
#define A20_FS_IOC_MEASURE_VERITY       0xc0046686u
#define A20_FS_IOC_READ_VERITY_METADATA 0xc0286687u
#define A20_FS_VERITY_FL                0x00100000u

typedef struct {
    __UINT32_TYPE__ version, algorithm, block_size, salt_size;
    __UINT64_TYPE__ salt_ptr;
    __UINT32_TYPE__ sig_size, reserved1;
    __UINT64_TYPE__ sig_ptr, reserved2[11];
} a20_verity_enable_t;
typedef struct {
    __UINT16_TYPE__ algorithm, size;
} a20_verity_digest_t;
typedef struct {
    __UINT64_TYPE__ type, offset, length, buf_ptr, reserved;
} a20_verity_metadata_t;

_Static_assert(sizeof(a20_verity_enable_t) == 128, "fs-verity enable ABI");
_Static_assert(sizeof(a20_verity_digest_t) == 4, "fs-verity digest ABI");
_Static_assert(sizeof(a20_verity_metadata_t) == 40, "fs-verity metadata ABI");
#endif
