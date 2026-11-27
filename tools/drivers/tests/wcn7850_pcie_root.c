#include "surface_pcie_smmu.h"
/* Cold DesignWare setup and a warm UEFI handoff on the dedicated WLAN port. */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "core/errno.h"
#include "surface_wcn.h"
#include "surface_wcn_pcie.h"
#include "surface_wcn_power.h"
#define MASTER 4U
#define INTX_DISABLE 1024U
#define RCB_128 8U
#define ENABLE (1U << 31)
#define CFG_SHIFT (1U << 28)
#define MSI_ENABLE (1U << 16)
#define EP_MSI_CAP 0xa0U
#define EP_MSI_CAP_VALUE (0x018a0000U | 0x5005U)
static uint32_t dbi[1024], atu[1024], cfg[1024], bar[1024], parf[1025], pcs[32];
static unsigned writes, fail_at, boot_attempts, resets, pbl_resets;
static unsigned elapsed_us, link_active_at;
static unsigned aer_header_reads;
static bool boot_reset_done, early_master_expected;
static bool fail_msi_enable_readback, msi_fallback_expected;
static uint32_t endpoint_msi_format;
static bool link_trained;
static bool bar_sizing, fail_before_dma, reset_stuck;
static struct surface_wcn_power power;
static unsigned bandwidth_updates;
static bool bandwidth_rejected;

int surface_wcn_power_vote_link(struct surface_wcn_power *active_power,
                                unsigned speed, unsigned lanes)
{
 assert(active_power == &power && speed == 3 && lanes == 2);
 assert(!boot_attempts && !(cfg[1] & INTX_DISABLE));
 bandwidth_updates++;
 return bandwidth_rejected ? -EIO : 0;
}

void udelay(unsigned us){elapsed_us += us;}
void klog(int level,const char *fmt,...){(void)level;(void)fmt;}

static unsigned offset(const volatile void *reg, uint32_t *bank, size_t bytes)
{
 uintptr_t off = (uintptr_t)reg - (uintptr_t)bank;
 return off < bytes ? off : UINT32_MAX;
}

static uint32_t *lookup(const volatile void *reg)
{
 const struct { uint32_t *bank; size_t bytes; } banks[] = {
  {dbi, sizeof(dbi)}, {atu, sizeof(atu)}, {cfg, sizeof(cfg)},
  {bar, sizeof(bar)}, {parf, sizeof(parf)}, {pcs, sizeof(pcs)},
 };
 for (unsigned n = 0; n < sizeof(banks)/sizeof(banks[0]); n++) {
  unsigned off = offset(reg, banks[n].bank, banks[n].bytes);
  if (off < banks[n].bytes) {
   assert(!(off & 3));
   return &banks[n].bank[off / 4];
  }
 }
 assert(!"read or write outside modeled PCIe registers");
 return NULL;
}

int surface_wcn_try_read32(const volatile void *reg, uint32_t *value)
{
 *value = *lookup(reg);
 if (reg == &cfg[EP_MSI_CAP/4] && (*value & MSI_ENABLE) &&
     boot_reset_done && fail_msi_enable_readback) {
  fail_msi_enable_readback = false;
  return -EIO;
 }
 if (reg == &dbi[0x11c/4] || reg == &cfg[0x11c/4])
  aer_header_reads++;
 if (reg == &cfg[0]) {
  assert((atu[1] & ENABLE) && !(atu[1] & CFG_SHIFT) && atu[5] == 0x01000000);
  if (link_trained)
   assert(elapsed_us - link_active_at >= 100000);
 }
 if (reg == &cfg[4] && bar_sizing)
  *value = 0xffe00004U;
 return 0;
}

int surface_wcn_try_write32(volatile void *reg, uint32_t value)
{
 if (++writes == fail_at)
  return -EIO;
 uint32_t *cell = lookup(reg);
 if (cell == &dbi[4] || cell == &cfg[4]) {
  value = (value & ~15U) | 4U;
  if (cell == &cfg[4]) {
   assert(!(cfg[1] & (MASTER | 2U)));
   bar_sizing = value == 0xfffffff4U;
  }
 }
 if (cell == &dbi[0x80c/4])
  value &= ~(1U<<17); /* directed speed change self clears */
 if (cell == &dbi[2] || cell == &dbi[0x7c/4] || cell == &dbi[0x18c/4])
  assert(dbi[0x8bc/4] & 1);
 if (cell == &dbi[1] || cell == &cfg[1])
  value = (*cell & 0xffff0000U) | (value & 0xffffU);
 if (cell == &dbi[SURFACE_WCN_PCIE_MSI_STATUS/4])
  value = *cell & ~value; /* W1C */
 if (cell == &cfg[0x6c/4] && (*cell & 3U) == 3U && !(value & 3U)) {
  assert(!(cfg[1] & MASTER) && !(cfg[EP_MSI_CAP/4] & MSI_ENABLE));
  /* A D3hot to D0 reset can reset both BAR and command. */
  cfg[4] = 4;
  cfg[1] &= 0xffff0000U;
  cfg[0x58/4] &= ~(1U << 21);
 }
 if (cell == &parf[SURFACE_WCN_PCIE_LTSSM/4] && (value & SURFACE_WCN_PCIE_LTSSM_ENABLE)) {
  link_active_at = elapsed_us;
  link_trained = true;
  dbi[0x80/4] |= (1U << 29) | (2U << 20) | (3U << 16);
 }
 *cell = value;
 return 0;
}

void *driver_dma_buffer_data(const struct driver_dma_buffer *buffer)
{
 return (void *)buffer;
}

int wcn7850_chip_reset(struct wcn7850_bus *p, struct wcn7850_reset *reset)
{
 assert(surface_pcie_dma_ready(&p->dma) && p->dma.firmware_owned);
 assert(!!(cfg[1] & MASTER) == early_master_expected);
 if (early_master_expected)
  assert((cfg[0x60/4] & 11U) == (dbi[0x80/4] & RCB_128));
 assert((cfg[1] & INTX_DISABLE) && !(cfg[EP_MSI_CAP/4] & MSI_ENABLE));
 assert(p->bar == (void *)bar && atu[0x200/4+5] == SURFACE_WCN_PCIE_MEM_BASE);
 assert(dbi[0x20/4] == 0x7c507c40U);
 bar[0x128/4] = 0;
 if (early_master_expected)
  cfg[0x60/4] &= ~RCB_128; /* Exercise reprogramming across cold SoC reset. */
 pbl_resets++;
 return 0;
}

int wcn7850_chip_reset_finish(struct wcn7850_bus *p, struct wcn7850_reset *reset)
{
 (void)p;
 return 0;
}

int wcn7850_mhi_reset_for_boot(volatile uint8_t *mmio)
{
 assert(mmio == (void *)bar && pbl_resets == 1 && !(cfg[EP_MSI_CAP/4] & MSI_ENABLE));
 boot_reset_done = true;
 return 0;
}

int wcn7850_mhi_boot(volatile uint8_t *mmio, void *arena, uint32_t dma,
                         const void *image, size_t length, const bool *closing,
                         bool *dma_published)
{
 (void)closing;
 assert(mmio == (void *)bar && arena == (void *)1 && dma == 0xde800000);
 assert(image && length && pbl_resets == 1 && (cfg[1] & MASTER));
 assert(boot_reset_done);
 assert((cfg[0x60/4] & 11U) == (dbi[0x80/4] & RCB_128));
 if (msi_fallback_expected) {
  assert(!(cfg[EP_MSI_CAP/4] & MSI_ENABLE));
  assert(dbi[SURFACE_WCN_PCIE_MSI_ADDR/4] == 0x81000000U);
 } else {
  assert(cfg[EP_MSI_CAP/4] == (endpoint_msi_format | MSI_ENABLE | (4U << 20)));
  assert(cfg[(EP_MSI_CAP+4)/4] == SURFACE_WCN_PCIE_CFG_BASE);
  bool wide = (endpoint_msi_format & (1U << 23)) != 0;
  unsigned data = (EP_MSI_CAP + (wide ? 12 : 8)) / 4;
  if (wide)
   assert(cfg[(EP_MSI_CAP+8)/4] == 0);
  assert(cfg[data] == 0x12340000U);
  assert(cfg[data+1] == ((endpoint_msi_format & (1U << 24)) ? 0xffff0000U : ~0U));
  assert(cfg[data+2] == 0x89abcdefU);
  assert(dbi[SURFACE_WCN_PCIE_MSI_ADDR/4] == SURFACE_WCN_PCIE_CFG_BASE);
  assert(dbi[SURFACE_WCN_PCIE_MSI_ENABLE/4] == 0xffffU);
  assert(dbi[SURFACE_WCN_PCIE_MSI_MASK/4] == ~0U);
 }
 assert(bandwidth_updates == 1);
 boot_attempts++;
 assert(!*dma_published);
 if (fail_before_dma)
  return -ETIMEDOUT;
 *dma_published = true;
 return 0;
}

int wcn7850_mhi_reset(volatile uint8_t *mmio)
{
 assert(mmio == (void *)bar);
 resets++;
 return reset_stuck ? -ETIMEDOUT : 0;
}

int surface_pcie_smmu_stop(struct wcn7850_dma *dma)
{
 assert(!(cfg[1] & MASTER));
 if (boot_reset_done)
  assert(!(cfg[EP_MSI_CAP/4] & MSI_ENABLE));
 dma->arena = NULL;
 dma->arena_dma = 0;
 return 0;
}
static struct wcn7850_bus setup(void){
 memset(dbi,0,sizeof(dbi));writes=fail_at=0;
 memset(atu,0,sizeof(atu));
 dbi[0]=0x011117cb;dbi[4/4]=1U<<20;dbi[0x34/4]=0x70;dbi[0x70/4]=0x10;
 dbi[0x7c/4]=0x1c14;dbi[0x8bc/4]=0xa0;dbi[0x10/4]=4;
 dbi[0x100/4]=0x18010001;dbi[0x180/4]=0x00010019;
 dbi[0x890/4]=0x03002001;dbi[0x8a8/4]=0x01ffffff;dbi[0x8ac/4]=0x80000000;
 dbi[0x900/4]=0xffffffffU;
 return (struct wcn7850_bus){.dbi=(void*)dbi,.atu=(void*)atu};
}

static void test_inbound_windows(void)
{
 unsigned first = SURFACE_WCN_ATU_INBOUND_CTRL2 / 4;
 unsigned last = first + (SURFACE_WCN_ATU_WINDOWS - 1) * SURFACE_WCN_ATU_STRIDE / 4;
 unsigned expected = 1U | (1U << (SURFACE_WCN_ATU_WINDOWS - 1));
 struct wcn7850_bus p = setup();
 atu[first] = ENABLE | 0x80;
 atu[last] = ENABLE | 0x40;
 assert(!surface_wcn_pcie_setup_root(&p) && p.inbound_owned == expected);
 assert(atu[first] == 0x80 && atu[last] == 0x40);
 assert(!surface_wcn_pcie_restore(&p) && !p.inbound_owned);
 assert(atu[first] == (ENABLE | 0x80) && atu[last] == (ENABLE | 0x40));

 p = setup();
 atu[first] = ENABLE;
 atu[last] = ENABLE;
 fail_at = 2;
 assert(surface_wcn_pcie_setup_root(&p) == -EIO && p.inbound_owned == expected);
 assert(!atu[first] && atu[last] == ENABLE);
 fail_at = writes + 1;
 assert(surface_wcn_pcie_restore(&p) == -EIO && p.inbound_owned == expected);
 assert(!surface_wcn_pcie_restore(&p) && !p.inbound_owned);
 assert(atu[first] == ENABLE && atu[last] == ENABLE);
 puts("PASS: inherited inbound iATU disabled and restored across a partial failure");
}

static void setup_endpoint_msi(uint32_t format)
{
 endpoint_msi_format = format;
 cfg[EP_MSI_CAP/4] = format | MSI_ENABLE;
 unsigned data = (EP_MSI_CAP + ((format & (1U << 23)) ? 12 : 8)) / 4;
 cfg[data] = 0x1234abcdU;
 cfg[data+1] = ~0U;
 cfg[data+2] = 0x89abcdefU;
}

static struct wcn7850_bus setup_handoff(void)
{
 struct wcn7850_bus p = setup();
 memset(atu, 0, sizeof(atu));
 memset(cfg, 0, sizeof(cfg));
 memset(bar, 0, sizeof(bar));
 memset(parf, 0, sizeof(parf));
 memset(pcs, 0, sizeof(pcs));
 resets = pbl_resets = boot_attempts = 0;
 elapsed_us = link_active_at = 0;
 link_trained = false;
 bar_sizing = fail_before_dma = reset_stuck = false;
 boot_reset_done = early_master_expected = false;
 fail_msi_enable_readback = msi_fallback_expected = false;
 bandwidth_updates = 0;
 bandwidth_rejected = false;
 p.atu = (void *)atu;
 p.config = (void *)cfg;
 p.mem = (void *)bar;
 p.parf = (void *)parf;
 p.pcs = (void *)pcs;
 p.dma = (struct wcn7850_dma){.arena = (void *)1, .arena_dma = 0xde800000,
                                   .firmware_owned = true};
 dbi[0x900/4] = 0xffffffffU;
 dbi[0x80/4] = (1U << 29) | (2U << 20) | (3U << 16) | RCB_128;
 dbi[0x18/4] = 0x00ff0100;
 dbi[0x20/4] = 0x7c707c60;
 dbi[1] |= 6;
 dbi[SURFACE_WCN_PCIE_MSI_ADDR/4] = 0x81000000U;
 dbi[SURFACE_WCN_PCIE_MSI_ENABLE/4] = 1;
 dbi[SURFACE_WCN_PCIE_MSI_MASK/4] = 0x80000000U;
 cfg[0] = 0x110717cb;
 cfg[1] = (1U << 20) | 6;
 cfg[2] = 0x02800001;
 cfg[4] = 0x80000004;
 cfg[0x2c/4] = 0x110717cb;
 cfg[0x34/4] = EP_MSI_CAP;
 setup_endpoint_msi(EP_MSI_CAP_VALUE);
 cfg[0x50/4] = 0x6810;
 cfg[0x60/4] = 3;
 cfg[0x68/4] = 1;
 bar[0] = 0x1000;
 bar[8/4] = 0x1000000;
 bar[0x28/4] = 0x100;
 bar[0x128/4] = 2;
 /* UEFI used a broad CFG shift region and a non-identity memory region. */
 memcpy(atu, (uint32_t[]){4, ENABLE|CFG_SHIFT, 0x7c100000, 0, 0x7c1fffff, 0, 0, 0, 0}, 36);
 memcpy(&atu[0x200/4], (uint32_t[]){0, ENABLE, 0x7c300000, 0, 0x7dffffff,
                                  0x80000000, 0, 0, 0}, 36);
 memcpy(&atu[0x400/4], (uint32_t[]){2, ENABLE, 0x7c200000, 0, 0x7c2fffff, 0, 0, 0, 0}, 36);
 return p;
}

static void test_handoff(void)
{
 static const char image[] = "firmware";
 uint32_t original[sizeof(atu)/sizeof(*atu)];
 struct wcn7850_bus p = setup_handoff();
 memcpy(original, atu, sizeof(original));
 assert(!surface_wcn_pcie_boot(&p, &power, image, sizeof(image)));
 assert(boot_attempts == 1 && pbl_resets == 1 && p.dma.firmware_owned);
 dbi[SURFACE_WCN_PCIE_MSI_STATUS/4] = 0x80000081U;
 assert(!wcn7850_bus_poll_msi(&p));
 assert(dbi[SURFACE_WCN_PCIE_MSI_STATUS/4] == 0x80000000U);
 assert(!surface_wcn_pcie_restore(&p) && resets == 1 && !p.dma.arena);
 assert(!memcmp(original, atu, sizeof(original)));
 assert(dbi[0x20/4] == 0x7c707c60 && cfg[4] == 0x80000004 && cfg[0x60/4] == 3);
 assert(!(cfg[1] & MASTER) && (cfg[1] & INTX_DISABLE) && !(cfg[EP_MSI_CAP/4] & MSI_ENABLE));
 assert(dbi[SURFACE_WCN_PCIE_MSI_ADDR/4] == 0x81000000U);
 assert(dbi[SURFACE_WCN_PCIE_MSI_ENABLE/4] == 1);
 assert(dbi[SURFACE_WCN_PCIE_MSI_MASK/4] == 0x80000000U);

 /* The live endpoint reports 0x014b7005 (32-bit, per-vector masking,
  * 16 messages enabled). The fixture links to PCI Express at 0x50. */
 for (unsigned wide = 0; wide <= 1; wide++) {
  for (unsigned masked = 0; masked <= 1; masked++) {
   p = setup_handoff();
   setup_endpoint_msi(0x000a5005U | (wide << 23) | (masked << 24));
   assert(!surface_wcn_pcie_boot(&p, &power, image, sizeof(image)));
   assert(p.active_msi_cap == EP_MSI_CAP && !surface_wcn_pcie_restore(&p));
  }
 }
 puts("PASS: both MSI address widths and mask layouts preserve reserved and pending fields");

 p = setup_handoff();
 dbi[0x80/4] &= ~RCB_128;
 cfg[0x60/4] |= RCB_128;
 assert(!surface_wcn_pcie_boot(&p, &power, image, sizeof(image)));
 assert(!(cfg[0x60/4] & RCB_128));
 assert(!surface_wcn_pcie_restore(&p) && cfg[0x60/4] == (3U | RCB_128));

 p = setup_handoff();
 fail_msi_enable_readback = true;
 msi_fallback_expected = true;
 assert(!surface_wcn_pcie_boot(&p, &power, image, sizeof(image)));
 assert(boot_attempts == 1 && !p.active_msi_cap && !p.msi_receiver_owned);
 assert(!surface_wcn_pcie_restore(&p));
 assert(!(cfg[EP_MSI_CAP/4] & MSI_ENABLE) && !memcmp(original, atu, sizeof(original)));
 assert(dbi[SURFACE_WCN_PCIE_MSI_ADDR/4] == 0x81000000U);

 p = setup_handoff();
 bandwidth_rejected = true;
 assert(surface_wcn_pcie_boot(&p, &power, image, sizeof(image)) == -EIO);
 assert(bandwidth_updates == 1 && !boot_attempts && !p.mhi_dma_published);
 cfg[1] &= ~MASTER; /* test fixture inherited command; no driver-owned DMA was armed */
 assert(!surface_wcn_pcie_restore(&p) && !memcmp(original, atu, sizeof(original)));

 p = setup_handoff();
 fail_before_dma = true;
 dbi[0x100/4] = cfg[0x100/4] = 0x00010001U;
 dbi[0x104/4] = 1U << 20; /* Unsupported Request is sticky */
 aer_header_reads = 0;
 assert(surface_wcn_pcie_boot(&p, &power, image, sizeof(image)) == -ETIMEDOUT);
 assert(boot_attempts == 1 && !p.mhi_dma_published);
 assert(aer_header_reads == 2 && dbi[0x104/4] == (1U << 20));
 assert(!surface_wcn_pcie_restore(&p) && !resets && !p.dma.arena);
 assert(!memcmp(original, atu, sizeof(original)));

 p = setup_handoff();
 cfg[0x58/4] = 1U << 21;
 assert(surface_wcn_pcie_boot(&p, &power, image, sizeof(image)) == -ETIMEDOUT && !boot_attempts);
 assert(surface_wcn_pcie_restore(&p) == -ETIMEDOUT && p.dma.arena);
 cfg[0x58/4] = 0;
 assert(!surface_wcn_pcie_restore(&p) && !memcmp(original, atu, sizeof(original)));

 p = setup_handoff();
 cfg[0x6c/4] = 0x103;
 cfg[0x58/4] = 1U << 21; /* stale until the transition from D3hot to D0 */
 assert(!surface_wcn_pcie_boot(&p, &power, image, sizeof(image)));
 assert(boot_attempts == 1 && !cfg[0x6c/4] && cfg[4] == 0x7c400004);
 cfg[0x58/4] = 1U << 21;
 assert(surface_wcn_pcie_restore(&p) == -ETIMEDOUT && p.dma.arena);
 cfg[0x58/4] = 0;
 assert(!surface_wcn_pcie_restore(&p) && resets == 1 && !p.dma.arena);
 assert(cfg[4] == 0x80000004 && !memcmp(original, atu, sizeof(original)));

 p = setup_handoff();
 assert(!surface_wcn_pcie_boot(&p, &power, image, sizeof(image)));
 reset_stuck = true;
 assert(surface_wcn_pcie_restore(&p) == -ETIMEDOUT && p.dma.arena && resets == 1);
 parf[SURFACE_WCN_PCIE_LTSSM/4] = SURFACE_WCN_PCIE_FLUSH_MODE;
 assert(surface_wcn_pcie_restore_after_perst(&p) == -ETIMEDOUT && p.draining_after_perst);
 dbi[0x80/4] = 0;
 assert(surface_wcn_pcie_restore(&p) == -ETIMEDOUT && p.dma.arena);
 parf[SURFACE_WCN_PCIE_PARF_STATUS/4] = SURFACE_WCN_PCIE_FLUSH_COMPLETED;
 assert(!surface_wcn_pcie_restore(&p) && !p.dma.arena && !p.draining_after_perst);
 assert(resets == 1 && !memcmp(original, atu, sizeof(original)));
 puts("PASS: physical reset retains DMA until link-down and FLUSH_COMPLETED, then finishes without endpoint MMIO");

 p = setup_handoff();
 /* A duplicate overlapping route is ambiguous and must remain untouched. */
 memcpy(&atu[0x600/4], atu, 36);
 memcpy(original, atu, sizeof(original));
 assert(surface_wcn_pcie_boot(&p, &power, image, sizeof(image)) == -EBUSY && !p.command_changed);
 cfg[1] &= ~MASTER; /* no test-owned endpoint command or DMA was ever published */
 assert(!surface_wcn_pcie_restore(&p) && !memcmp(original, atu, sizeof(original)));

 p = setup_handoff();
 dbi[0x80/4] = RCB_128;
 p.cold_endpoint = true;
 bar[0x128/4] = 0;
 early_master_expected = true;
 parf[0x1000/4] = 4;
 parf[SURFACE_WCN_PCIE_LTSSM/4] = SURFACE_WCN_PCIE_CLEAR_FLUSH;
 pcs[0x40/4] = pcs[0x44/4] = 3;
 assert(!surface_wcn_pcie_boot(&p, &power, image, sizeof(image)) && p.started_link);
 assert(link_trained);
 assert(!surface_wcn_pcie_restore(&p) && !parf[SURFACE_WCN_PCIE_LTSSM/4]);
 puts("PASS: endpoint completion boundary matches the root before bus mastering and after cold SoC reset");
 puts("PASS: first cold Gen3 endpoint config request waits at least 100 ms after link training");
 puts("PASS: firmware CFG0/BAR remap, endpoint BME/MSI draining and MHI handoff with both windows restored");
}
int main(void){
 struct wcn7850_bus p=setup();assert(!surface_wcn_pcie_setup_root(&p));
 assert(dbi[0x710/4]==(3U<<16|1U<<5));assert((dbi[0x7c/4]&0x7ff)==0x23);
 assert(dbi[8/4]==0x06040000&&dbi[0x10/4]==4&&dbi[0x8bc/4]==0xa0);
 assert(dbi[0x18c/4] == 0x55555555 && dbi[0x890/4] == 0x2000);
 assert(dbi[0x8a8/4] == 0xe0 && dbi[0x8ac/4] == 0x800155a1);
 unsigned total=writes;
 for(unsigned n=1;n<total;n++){
  p=setup();fail_at=n;assert(surface_wcn_pcie_setup_root(&p)==-EIO);
  assert(!(dbi[0x8bc/4]&1));
 }
 p=setup();dbi[0x100/4]=0x10010001;
 assert(surface_wcn_pcie_setup_root(&p)==-EPROTO&&dbi[0x8bc/4]==0xa0);
 p=setup();dbi[0]=0xffffffff;assert(surface_wcn_pcie_setup_root(&p)==-ENODEV&&!writes);
 puts("PASS: cold x2 root setup programs Gen3 EQ, tolerates fixed BAR bits and restores RO permission");
 test_inbound_windows();
 test_handoff();
}
