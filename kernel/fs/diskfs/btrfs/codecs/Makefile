# Invoked from the repository root for the kernel, native services and image tests.
codec := kernel/fs/diskfs/btrfs/codecs
contrib := kernel/external/f-stack/freebsd/contrib
zlib := $(contrib)/zlib
zstd := $(contrib)/zstd/lib
zlib_names := adler32 crc32 deflate trees inflate inffast inftrees zutil
zstd_src := $(filter-out %/zstdmt_compress.c %/pool.c %/threading.c,$(foreach part,common compress decompress,$(wildcard $(zstd)/$(part)/*.c)))
objects := $(addprefix $(OUT)/zlib/,$(addsuffix .o,$(zlib_names))) $(patsubst $(zstd)/%.c,$(OUT)/zstd/%.o,$(zstd_src)) $(OUT)/stream.o
flags := $(CFLAGS) -O2 -std=gnu11 -ffreestanding -fno-strict-aliasing -Wno-error -Wno-incompatible-pointer-types -MMD -MP -I$(codec)/include -include $(codec)/allocator.h \
         -I$(zlib) -I$(zstd) -I$(zstd)/common -DZ_SOLO -DZ_PREFIX -DZSTD_LEGACY_SUPPORT=0 -DDYNAMIC_BMI2=0 -DZSTD_COMPRESS_HEAPMODE=1 -DZSTD_NO_INTRINSICS -DXXH_NAMESPACE=A20_BTRFS_
all: $(OUT)/libbtrfs-codecs.a
$(OUT)/libbtrfs-codecs.a: $(objects)
	$(AR) rcs $@ $^
$(OUT)/zlib/%.o: $(zlib)/%.c $(codec)/Makefile
	@mkdir -p $(dir $@)
	$(CC) $(flags) -c $< -o $@
$(OUT)/zstd/%.o: $(zstd)/%.c $(codec)/Makefile
	@mkdir -p $(dir $@)
	$(CC) $(flags) -c $< -o $@
$(OUT)/stream.o: $(codec)/stream.c $(codec)/Makefile
	@mkdir -p $(dir $@)
	$(CC) $(flags) -c $< -o $@
-include $(objects:.o=.d)
