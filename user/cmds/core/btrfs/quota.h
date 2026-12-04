#ifndef A20_BTRFS_QUOTA_H
#define A20_BTRFS_QUOTA_H

#include <stdint.h>

int btrfs_group_id(const char *, uint64_t *);
int quota_command(int argc, char **argv);

#endif
