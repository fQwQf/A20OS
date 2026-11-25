/* Production MHI boot and both IPCR channels against modeled device DMA. */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "core/errno.h"
#include "surface_wcn_mhi.h"
#include "surface_pcie_smmu.h"
#define BAR 0x7c400000UL
#define BHI 0x100U
#define BHIE 0x224U
#define SEGMENT (512U<<10)
#define EVENT_DB 0x700U
#define CHANNEL_DB 0x300U
#define WAKE_DB (CHANNEL_DB + 127 * 8)
struct mhi_test_context {
    uint32_t config, type, event_ring;
    uint64_t base, length, read, write;
} __attribute__((packed));
struct mhi_test_tre {
    uint64_t ptr;
    uint32_t data, flags;
};
static uint32_t regs[0x1000/4];static unsigned elapsed,bhi_at,bhie_at,reset_at,reads;
static unsigned bhi_delay,bhie_delay,cancel_at;static bool closing,stuck;
static unsigned wakes, wake_recoveries, tx_doorbells, command_count;
static unsigned mission_event_dbs;
static bool dma_published, reset_waits_for_bhi, reset_stuck, bhie_echo_sequence;
static bool m0_waits_for_bhie;
static bool bhi_device_error, bhi_reject_source;
static bool corrupt_first_stage;
static unsigned bhi_source_reads;
static unsigned random_reads;
static uint8_t *arena;
static uint32_t dma_base = SURFACE_PCIE_DMA_BASE;

static void *dma(uint64_t address, size_t bytes)
{
    assert(address >= dma_base && bytes <= SURFACE_PCIE_DMA_SIZE &&
           address - dma_base <= SURFACE_PCIE_DMA_SIZE - bytes);
    return arena + (address - dma_base);
}

static void post_event(unsigned ring, struct mhi_test_tre event)
{
    struct mhi_test_context *events = dma(regs[0x60 / 4], 2 * sizeof(*events));
    struct mhi_test_context *ctx = &events[ring];
    assert(ctx->read != ctx->write);
    memcpy(dma(ctx->read, sizeof(event)), &event, sizeof(event));
    ctx->read = ctx->base + (ctx->read - ctx->base + sizeof(event)) % ctx->length;
}

static void complete_command(uint32_t doorbell)
{
    assert(mission_event_dbs == 3); /* Both rings rearmed after AMSS started. */
    struct mhi_test_context *ctx = dma(regs[0x68 / 4], sizeof(*ctx));
    assert(ctx->write == doorbell);
    if (ctx->read == doorbell)
        return;
    uint64_t address = ctx->read;
    struct mhi_test_tre *command = dma(address, sizeof(*command));
    assert(command->flags == ((20U + command_count) << 24 | 0x12U << 16));
    assert(command_count < 2);
    if (command_count == 0)
        post_event(0, (struct mhi_test_tre){.data = 2, .flags = 3U << 24 | 0x50U << 16});
    post_event(0, (struct mhi_test_tre){.ptr = address, .data = 1U << 24, .flags = 0x21U << 16});
    ctx->read = doorbell;
    command_count++;
}

static void advance(void){
 if(cancel_at&&elapsed>=cancel_at)__atomic_store_n(&closing,true,__ATOMIC_RELEASE);
 if(bhi_at&&!stuck&&elapsed>=bhi_at+bhi_delay){
  if (bhi_device_error) {
   regs[(BHI+0x2c)/4]=~0U;
   regs[(BHI+0x30)/4]=0xef0e0003U;
  } else {
   regs[(BHI+0x2c)/4]=2U<<30;
   regs[(BHI+0x28)/4]=1;
   regs[0x48/4]=0x101;
  }
  bhi_at=0;
 }
 if(bhie_at&&!stuck&&elapsed>=bhie_at+bhie_delay){
  uint32_t sequence=bhie_echo_sequence?(regs[(BHIE+0x3c)/4]&0x3fffffffU):0;
  regs[(BHIE+0x44)/4]=(2U<<30)|sequence;
  regs[(BHI+0x28)/4]=2;regs[0x48/4]=0x201;bhie_at=0;
 }
 if(reset_at && elapsed>=reset_at+5 && !reset_stuck &&
    (!reset_waits_for_bhi || (regs[(BHI+0x2c)/4]>>30)==2)) {
  regs[0x38/4]=0;
  if((regs[0x48/4]>>8)==0xff)
   regs[0x48/4]=0;
  reset_at=0;
 }
}
void udelay(unsigned us){elapsed+=(us+999)/1000;advance();}
void klog(int level,const char *fmt,...){(void)level;(void)fmt;}
void random_fill(void *output, size_t size)
{
    assert(size == sizeof(uint32_t));
    uint32_t value = random_reads++ ? 0x81234567U : 0x80000000U;
    memcpy(output, &value, size);
}
void dma_sync_for_device(void *p, size_t n)
{
    assert((uintptr_t)p >= (uintptr_t)arena &&
           (uintptr_t)p - (uintptr_t)arena + n <= SURFACE_PCIE_DMA_SIZE);
    if (corrupt_first_stage && p == arena && n == SEGMENT)
        arena[n - 1] ^= 1;
}
void dma_sync_for_cpu(void *p,size_t n){dma_sync_for_device(p,n);}
int surface_wcn_try_read32(const volatile void *reg,uint32_t *value){unsigned off=(uintptr_t)reg-BAR;assert(off<sizeof(regs)&&!(off&3));reads++;advance();
 if(off==BHI+0x18)return -EIO; /* IMGTXDB readback is not part of submission. */
 if (off == BHI+0x08 || off == BHI+0x0c || off == BHI+0x10) bhi_source_reads++;
 *value=regs[off/4];return 0;}
int surface_wcn_try_write32(volatile void *reg,uint32_t value){unsigned off=(uintptr_t)reg-BAR;assert(off<sizeof(regs)&&!(off&3));
 if (off==BHI+0x08 && bhi_reject_source) return 0;
 regs[off/4]=value;
 if(off==BHI+0x18){assert(dma_published&&regs[(BHI+0x10)/4]==SEGMENT);bhi_at=elapsed+1;}
 if(off==0x38&&value&2){reset_at=elapsed+1;}
 else if(off==0x38&&(value&0xff00)==0x200&&!m0_waits_for_bhie)regs[0x48/4]=0x201;
 else if(off==0x38&&(value&0xff00)==0x400) {
  assert((regs[0x48/4]&0xff00)==0x300);
  regs[0x48/4]=0x401;
 }
 if(off==WAKE_DB) {
  assert(value==1);
  wakes++;
  if((regs[0x48/4]&0xff00)==0x400) {
   wake_recoveries++;
   regs[0x48/4]=0x201;
  }
 }
 if(off==BHIE+0x3c) {
  assert((regs[0x38/4]&0xff00)==0x200 && regs[(BHI+0x28)/4]==1);
  struct mhi_test_context *ch = dma(regs[0x58/4], 128 * sizeof(*ch));
  for (unsigned i = 20; i <= 21; i++)
   assert(ch[i].config == 0x200 && ch[i].type == i - 19 && ch[i].event_ring == 1);
  bhie_at=elapsed+1;
 }
 if ((off == EVENT_DB || off == EVENT_DB + 8) && regs[(BHI+0x28)/4] == 2)
  mission_event_dbs |= 1U << ((off - EVENT_DB) / 8);
 if(off==0x70)complete_command(value);
 if(off==CHANNEL_DB+20*8)tx_doorbells++;
 return 0;
}
static void setup(void){
 memset(regs,0,sizeof(regs));elapsed=bhi_at=bhie_at=reset_at=reads=cancel_at=0;closing=stuck=false;bhi_delay=bhie_delay=0;
 wakes=wake_recoveries=tx_doorbells=command_count=0;dma_base=SURFACE_PCIE_DMA_BASE;
 mission_event_dbs=0;
 random_reads=0;
 dma_published=reset_waits_for_bhi=reset_stuck=false;
 bhie_echo_sequence=true;
 m0_waits_for_bhie=false;
 bhi_device_error=bhi_reject_source=false;
 corrupt_first_stage=false;
 bhi_source_reads=0;
 regs[0]=0x100;regs[0x20/4]=EVENT_DB;regs[0x18/4]=CHANNEL_DB;regs[0x28/4]=BHI;regs[0x2c/4]=BHIE;
 memset(arena,0,SURFACE_PCIE_DMA_SIZE);
}
static int boot_after_reset(volatile uint8_t *bar, void *memory, uint32_t address,
                            const void *image, size_t bytes, const bool *cancel,
                            bool *published)
{
    assert(!surface_wcn_mhi_reset_for_boot(bar));
    return surface_wcn_mhi_boot(bar, memory, address, image, bytes, cancel, published);
}
static int receive_packet(void *opaque, const void *packet, size_t bytes)
{
    unsigned *delivered = opaque;
    assert(bytes == 4 && !memcmp(packet, "QRTR", bytes));
    (*delivered)++;
    return 0;
}

static void test_ipcr(const void *image, size_t bytes)
{
    setup();
    assert(!boot_after_reset((void *)BAR, arena, dma_base, image, bytes, NULL, &dma_published));
    assert(!surface_wcn_mhi_ipcr_start((void *)BAR, arena));
    assert(command_count == 2);
    struct mhi_test_context *channels = dma(regs[0x58 / 4], sizeof(*channels) * 128);
    assert(channels[20].event_ring == 1 && channels[21].event_ring == 1);
    assert(channels[20].config == 0x201 && channels[21].config == 0x201);
    struct mhi_test_context *events = dma(regs[0x60 / 4], 2 * sizeof(*events));
    assert(events[0].type == 1 && events[1].type == 1);
    assert(events[0].event_ring == 1 && events[1].event_ring == 2);
    assert(events[0].config == 0 && events[1].config == (1U << 16));

    assert(!surface_wcn_mhi_send((void *)BAR, arena, "QRTR", 4));
    struct mhi_test_tre *tx = dma(channels[20].read, sizeof(*tx));
    assert(tx->data == 4 && !memcmp(dma(tx->ptr, tx->data), "QRTR", 4));
    assert(tx_doorbells == 1);
    regs[0x48 / 4] = 0x301;
    post_event(0, (struct mhi_test_tre){.data = 3U << 24, .flags = 0x20U << 16});
    assert(!surface_wcn_mhi_poll((void *)BAR, arena, NULL, NULL));
    assert(wake_recoveries == 1 && tx_doorbells == 2);

    post_event(1, (struct mhi_test_tre){.data = 6U << 24, .flags = 20U << 24 | 0x22U << 16});
    post_event(1, (struct mhi_test_tre){.ptr = channels[20].read, .data = 2U << 24 | 4,
                                      .flags = 20U << 24 | 0x22U << 16});
    struct mhi_test_tre *rx = dma(channels[21].read, sizeof(*rx));
    memcpy(dma(rx->ptr, 4), "QRTR", 4);
    post_event(1, (struct mhi_test_tre){.ptr = channels[21].read, .data = 2U << 24 | 4,
                                      .flags = 21U << 24 | 0x22U << 16});
    unsigned delivered = 0;
    assert(!surface_wcn_mhi_poll((void *)BAR, arena, receive_packet, &delivered));
    assert(tx_doorbells == 3 && delivered == 1);
    assert(!surface_wcn_mhi_send((void *)BAR, arena, "next", 4));
    post_event(1, (struct mhi_test_tre){.ptr = channels[20].base + sizeof(*tx), .data = 4U << 24 | 4,
                                      .flags = 20U << 24 | 0x22U << 16});
    post_event(1, (struct mhi_test_tre){.ptr = channels[21].base + sizeof(*rx), .data = 3U << 24 | 9000,
                                      .flags = 21U << 24 | 0x22U << 16});
    rx = dma(channels[21].base + 2 * sizeof(*rx), sizeof(*rx));
    memcpy(dma(rx->ptr, 4), "QRTR", 4);
    post_event(1, (struct mhi_test_tre){.ptr = channels[21].base + 2 * sizeof(*rx), .data = 2U << 24 | 4,
                                      .flags = 21U << 24 | 0x22U << 16});
    assert(!surface_wcn_mhi_poll((void *)BAR, arena, receive_packet, &delivered));
    assert(delivered == 2);
    assert(!surface_wcn_mhi_send((void *)BAR, arena, "next", 4));
    post_event(0, (struct mhi_test_tre){.data = 3U << 24, .flags = 0x40U << 16});
    assert(surface_wcn_mhi_poll((void *)BAR, arena, NULL, NULL) == -EIO);
    puts("PASS: MHI BHI/BHIE to IPCR channel start and duplex transfer, bandwidth hints, M1/M2 wake and doorbell replay");
}

static void test_packaged_firmware(const char *path)
{
    FILE *file = fopen(path, "rb");
    assert(file && !fseek(file, 0, SEEK_END));
    long size = ftell(file);
    assert(size > SEGMENT && size <= SURFACE_WCN_MHI_FW_MAX);
    assert(!fseek(file, 0, SEEK_SET));
    uint8_t *image = malloc(size);
    assert(image && fread(image, 1, size, file) == (size_t)size);
    fclose(file);

    setup();
    dma_base = 0xde800000U; /* First allocation from the Surface EL1 log. */
    assert(!boot_after_reset((void *)BAR, arena, dma_base, image, size, NULL, &dma_published));
    assert(regs[(BHI + 0x08) / 4] == dma_base && regs[(BHI + 0x10) / 4] == SEGMENT);
    assert(!memcmp(arena, image, SEGMENT));

    size_t offset = 0;
    if (size >= SEGMENT + 4 && !memcmp(image + SEGMENT, "\177ELF", 4))
        offset = SEGMENT;
    unsigned count = regs[(BHIE + 0x34) / 4] / (2 * sizeof(uint64_t));
    uint64_t *vectors = dma(regs[(BHIE + 0x2c) / 4], count * 2 * sizeof(*vectors));
    assert(count == ((size_t)size - offset + SEGMENT - 1) / SEGMENT);
    for (unsigned i = 0; i < count; i++) {
        size_t span = (size_t)size - offset > SEGMENT ? SEGMENT : (size_t)size - offset;
        assert(vectors[2 * i] == dma_base + offset && vectors[2 * i + 1] == span);
        assert(!memcmp(dma(vectors[2 * i], span), image + offset, span));
        offset += span;
    }
    assert(offset == (size_t)size);
    printf("PASS: installed WCN7850 amss.bin, %ld bytes, preserved across BHI and %u BHIE vectors\n", size, count);
    free(image);
}

int main(int argc, char **argv){
 assert(!posix_memalign((void **)&arena,4096,SURFACE_PCIE_DMA_SIZE));uint8_t *image=calloc(1,SEGMENT+1280);assert(image);memcpy(image,"\177ELF",4);
 setup();assert(surface_wcn_mhi_boot((void*)BAR,arena+1,SURFACE_PCIE_DMA_BASE,image,SEGMENT+1280,NULL,&dma_published)==-EINVAL&&!reads);
 assert(surface_wcn_mhi_boot((void*)BAR,NULL,SURFACE_PCIE_DMA_BASE,image,SEGMENT+1280,NULL,&dma_published)==-EINVAL&&!reads);
 setup();bhi_delay=3500;bhie_delay=4200;
 reset_waits_for_bhi=true;
 assert(!boot_after_reset((void*)BAR,arena,SURFACE_PCIE_DMA_BASE,image,SEGMENT+1280,&closing,&dma_published));
 assert(elapsed>=7700&&regs[(BHIE+0x34)/4]==32);
 assert(regs[(BHI+0x18)/4]==0x1234567U && random_reads==2);
 unsigned vector=regs[(BHIE+0x2c)/4]-SURFACE_PCIE_DMA_BASE;
 uint64_t *entry=(void*)(arena+vector);assert(entry[0]==SURFACE_PCIE_DMA_BASE&&entry[1]==SEGMENT&&entry[2]==SURFACE_PCIE_DMA_BASE+SEGMENT&&entry[3]==1280);
 puts("PASS: cold PBL begins BHI before reset clears and transfers the entire firmware over BHI/BHIE");
 setup();m0_waits_for_bhie=true;
 assert(!boot_after_reset((void*)BAR,arena,dma_base,image,SEGMENT+1280,NULL,&dma_published));
 assert(regs[(BHI+0x28)/4]==2 && regs[0x48/4]==0x201 && wakes==1);
 puts("PASS: SBL starts the second download even when M0 remains pending until mission mode");
 setup();memcpy(image+SEGMENT,"\177ELF",4);
 const uint32_t firmware_dma = 0xfa800000U;
 dma_base = firmware_dma;
 assert(!boot_after_reset((void*)BAR,arena,firmware_dma,image,SEGMENT+1280,NULL,&dma_published));
 vector=regs[(BHIE+0x2c)/4]-firmware_dma;entry=(void*)(arena+vector);
 assert(regs[(BHI+0x08)/4]==firmware_dma);
 assert(!regs[0x80/4] && !regs[0x84/4] && !regs[0x98/4] && !regs[0x9c/4]);
 assert(regs[0x88/4]==~0U && regs[0x8c/4]==15 && regs[0xa0/4]==~0U && regs[0xa4/4]==15);
 assert(regs[(BHIE+0x34)/4]==16&&entry[0]==firmware_dma+SEGMENT&&entry[1]==1280);
 puts("PASS: combined SBL/WLAN ELF selects the second image exactly as Linux does");
 setup();
 bhie_echo_sequence=false;
 regs[(BHIE+0x3c)/4]=0x80000001U;
 regs[(BHIE+0x44)/4]=0x80000002U;
 bhie_delay=30;
 assert(!boot_after_reset((void*)BAR,arena,dma_base,image,SEGMENT+1280,NULL,&dma_published));
 assert(elapsed>=40&&regs[(BHIE+0x3c)/4]==0x80000003U&&regs[(BHIE+0x44)/4]==0x80000000U);
 puts("PASS: BHIE preserves doorbell control bits and accepts fresh completion without sequence echo");
 setup();regs[0x48/4]=0xff04;reset_stuck=true;
 assert(boot_after_reset((void*)BAR,arena,SURFACE_PCIE_DMA_BASE,image,SEGMENT+1280,NULL,&dma_published)==-ETIMEDOUT&&!dma_published);
 setup();bhi_device_error=true;
 assert(boot_after_reset((void*)BAR,arena,dma_base,image,SEGMENT+1280,NULL,&dma_published)==-EIO);
 assert(dma_published && !bhie_at && bhi_source_reads == 6);
 setup();corrupt_first_stage=true;
 assert(boot_after_reset((void*)BAR,arena,dma_base,image,SEGMENT+1280,NULL,&dma_published)==-EIO);
 assert(!dma_published && !bhi_at && !bhi_source_reads);
 puts("PASS: corrupt staged firmware is rejected before publishing DMA");
 setup();bhi_reject_source=true;
 assert(boot_after_reset((void*)BAR,arena,dma_base,image,SEGMENT+1280,NULL,&dma_published)==-EIO);
 assert(!dma_published && !bhi_at && !bhie_at && bhi_source_reads==6);
 puts("PASS: BHI does not give the device DMA ownership when the source address write was lost");
 setup();closing=true;assert(surface_wcn_mhi_boot((void*)BAR,arena,SURFACE_PCIE_DMA_BASE,image,SEGMENT+1280,&closing,&dma_published)==-ESHUTDOWN&&!reads);
 setup();bhi_delay=10000;cancel_at=17;
 assert(boot_after_reset((void*)BAR,arena,SURFACE_PCIE_DMA_BASE,image,SEGMENT+1280,&closing,&dma_published)==-ESHUTDOWN&&elapsed==17&&!bhie_at&&dma_published);
 assert(!surface_wcn_mhi_reset((void*)BAR)); /* teardown still progresses with closing set */
 setup();bhie_delay=10000;cancel_at=19;
 assert(boot_after_reset((void*)BAR,arena,SURFACE_PCIE_DMA_BASE,image,SEGMENT+1280,&closing,&dma_published)==-ESHUTDOWN&&elapsed==19&&bhie_at&&dma_published);
 setup();stuck=true;
 assert(boot_after_reset((void*)BAR,arena,SURFACE_PCIE_DMA_BASE,image,SEGMENT+1280,&closing,&dma_published)==-ETIMEDOUT&&elapsed==90010&&dma_published);
 puts("PASS: cancellation interrupts both downloads; cleanup reset stays available; stuck firmware respects the 90-second budget");
 test_ipcr(image, SEGMENT+1280);
 if (argc == 2)
  test_packaged_firmware(argv[1]);
 free(image);free(arena);
}
