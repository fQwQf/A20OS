ROCK5B_FIRMWARE_DIR ?= build/rock5b/firmware
ROCK5B_IMAGE ?= build/rock5b/a20os-rock5b-sdcard.img
ROCK5B_IMAGE_MIB ?= 128

.PHONY: rock5b-prepare rock5b-sdcard
rock5b-prepare:
	$(PYTHON) tools/boards/rock5b.py prepare --out $(ROCK5B_FIRMWARE_DIR)

rock5b-sdcard: kernel-bundle
	@test "$(BOARD)" = rock5b || { echo "rock5b-sdcard requires BOARD=rock5b" >&2; exit 1; }
	$(PYTHON) tools/boards/rock5b.py sdcard --firmware $(ROCK5B_FIRMWARE_DIR) \
		--bundle build/rock5b/handoff --output $(ROCK5B_IMAGE) --size-mib $(ROCK5B_IMAGE_MIB)
