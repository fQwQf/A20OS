# 旧日志调用保留清单

普通内核、板级和驱动日志使用 `klog_event`。固定子系统使用显式 `facility`，无标签或需保留动态标签的旧消息可以传入 `NULL`，使格式化文本保持原样。

下列位置和行号对应迁移提交 `9501bb9b` 中的源码。清单覆盖仓库自有内核、板级及内建和可加载驱动中的保留项，最后一节列出早期启动、串口交互与致命故障的控制台入口。

## 延迟求值（76 条）

旧宏先检查运行级别，再求值参数。启用日志的构建中，`klog_event` 会在进入函数前按 C 语义求值所有实参。这些调用保留旧宏，以便在运行级别过滤时跳过查询、探测、快照或调用点的其他表达式。

- `kernel/arch/aarch64/platform/kexec.c:201` · `kinfo` · `"[KEXEC] stopping CPUs from cpu=%u online=0x%x\n"`。级别检查通过后才求值 `arch_current_cpu_id()`、`smp_online_cpu_mask()`。
- `kernel/arch/arm32/platform/kexec.c:180` · `kinfo` · `"[KEXEC] stopping CPUs from cpu=%u online=0x%x\n"`。级别检查通过后才求值 `arch_current_cpu_id()`、`smp_online_cpu_mask()`。
- `kernel/arch/common/riscv/kexec.c:162` · `kinfo` · `"[KEXEC] stopping harts from cpu=%u online=0x%x\n"`。级别检查通过后才求值 `arch_current_cpu_id()`、`smp_online_cpu_mask()`。
- `kernel/arch/loongarch64/platform/kexec.c:165` · `kinfo` · `"[KEXEC] stopping CPUs from cpu=%u online=0x%x\n"`。级别检查通过后才求值 `arch_current_cpu_id()`、`smp_online_cpu_mask()`。
- `kernel/arch/riscv64/platform/asid.c:36` · `kinfo` · `"[MM] RISC-V ASID mask=0x%lx bits=%u\n"`。级别检查通过后才求值 `__builtin_popcountll()`。
- `kernel/arch/x86_64/platform/kexec.c:265` · `kinfo` · `"[KEXEC] stopping CPUs from cpu=%u online=0x%x\n"`。级别检查通过后才求值 `arch_current_cpu_id()`、`smp_online_cpu_mask()`。
- `kernel/arch/x86_64/platform/timer.c:586` · `kinfo` · `"[TIME] clocksource=%s frequency=%llu counter_bits=%u TSC-invariant=%d; %s\n"`。级别检查通过后才求值 `has_invariant_tsc()`。
- `kernel/arch/x86_64/platform/timer.c:595` · `kinfo` · `"[TIME] cpu=%u TSC anchor initialized=%u; verification pending; user TSC vDSO disabled\n"`。级别检查通过后才求值 `arch_current_cpu_id()`。
- `kernel/cluster/ssi.c:236` · `kinfo` · `"[SSI] worker slice epoch=%lu pid=%d pages=%u user-ticks=%lu " "reason=%u result=%d\n"`。级别检查通过后才求值 `proc_current()`。
- `kernel/drivers/block/virtio_scsi.c:243` · `kerr` · `"[VIRTIO-SCSI] queue %u unavailable (max=%u ready=%u)\n"`。级别检查通过后才求值 `read32()`。
- `kernel/drivers/bus/pci_bus.c:1740` · `kerr` · `"[VIRTIO-PCI] %s: incomplete capabilities type=%d found=0x%x notify-mult=%u cap-ptr=0x%x\n"`。级别检查通过后才求值 `pci_read8()`。
- `kernel/drivers/bus/pci_msix.c:527` · `kerr` · `"[MSI-X] cpu %d is outside the 0..%d message-signalled window\n"`。级别检查通过后才求值 `arch_irq_msix_cpu_count()`。
- `kernel/drivers/bus/pci_msix.c:618` · `kerr` · `"[MSI-X] cpu %d is outside the 0..%d message-signalled window\n"`。级别检查通过后才求值 `arch_irq_msix_cpu_count()`。
- `kernel/drivers/hid/i2c-hid-synaptics.h:49` · `kinfo` · `"[I2C-HID] feature readback id=%u value=%02x len=%u result=%d\n"`。级别检查通过后才求值 `le16()`。
- `kernel/drivers/hid/i2c-hid.c:181` · `kinfo` · `"[I2C-HID] firmware attention input pin=%08x\n"`。级别检查通过后才求值 `readl()`。
- `kernel/drivers/i2c/i2c-designware.c:444` · `kwarn` · `"[I2C-DW] first timeout: addr=%02x len=%u status=%02x raw=%04x tx=%u rx=%u\n"`。级别检查通过后才求值 `dw_read()`。
- `kernel/drivers/iommu/arm_smmu_v2.c:152` · `kwarn` · `"%s SMMU read32 +0x%lx failed (%d)\n"`。级别通过后才执行参数里的内存读取或副作用。
- `kernel/drivers/iommu/arm_smmu_v2.c:162` · `kwarn` · `"%s SMMU write32 +0x%lx=0x%x failed (%d)\n"`。级别通过后才执行参数里的内存读取或副作用。
- `kernel/drivers/iommu/riscv_iommu.c:273` · `kerr` · `"[IOMMU] command failed op=0x%lx head=%u tail=%u csr=0x%x\n"`。级别检查通过后才求值 `iommu_read32()`。
- `kernel/drivers/net/e1000.c:1141` · `kinfo` · `"[E1000] ready: mac=%02x:%02x:%02x:%02x:%02x:%02x link=%s irq=%d%s%s ring=%u itr=%uus\n"`。级别检查通过后才求值 `e1000_read()`。
- `kernel/drivers/net/r8169.c:1200` · `kerr` · `"[R8169] loopback self-test failed at stage %d " "(locked=%u tnpds=%08x read=%08x)\n"`。级别检查通过后才求值 `r8169_read32()`。
- `kernel/drivers/net/rtw89_broker.c:456` · `kwarn` · `"[WIFI] DMA allocation refused: request=%lu resident=%lu budget=%u mask=%llx\n"`。级别检查通过后才求值 `dma_get_mask()`。
- `kernel/drivers/net/wireless/wcn7850/wcn7850_cc.c:66` · `kwarn` · `"[SURFACE-WCN] cookie CMEM claim failed start=0x%llx size=0x%llx claimed=0x%x rc=%d\n"`。级别检查通过后才求值 `wcn7850_bus_cmem()`。
- `kernel/drivers/net/wireless/wcn7850/wcn7850_cc.c:81` · `kinfo` · `"[SURFACE-WCN] cookie pre-PPT CMEM=0x%x REO_CFG1=0x%x WBM_CONVERT=0x%x\n"`。级别检查通过后才求值 `wcn7850_bus_cmem()`。
- `kernel/drivers/net/wireless/wcn7850/wcn7850_cc.c:96` · `kinfo` · `"[SURFACE-WCN] cookie tables: CMEM=0x%x SPT=%u pages TX=%u RX=%u\n"`。级别检查通过后才求值 `wcn7850_bus_cmem()`。
- `kernel/drivers/net/wireless/wcn7850/wcn7850_ce.c:269` · `kwarn` · `"[SURFACE-WCN] CE%u status HP reg=0x%x rc=%d DMA=0x%x rc=%d host_TP=0x%x posted=%u\n"`。级别检查通过后才求值 `get32()`。
- `kernel/drivers/net/wireless/wcn7850/wcn7850_ce.c:282` · `kwarn` · `"[SURFACE-WCN] CE%u %s host_HP=0x%x reg_HP=0x%x rc=%d reg_TP=0x%x rc=%d DMA_TP=0x%x rc=%d\n"`。级别检查通过后才求值 `get32()`。
- `kernel/drivers/net/wireless/wcn7850/wcn7850_ce.c:375` · `kinfo` · `"[SURFACE-WCN] first CE1 16-byte frame body LE32=0x%x,0x%x\n"`。级别检查通过后才求值 `get32()`。
- `kernel/drivers/net/wireless/wcn7850/wcn7850_htt.c:128` · `kinfo` · `"[SURFACE-WCN] HTT RX ring=%u pdev=%u fw_id=%u type=%u entries=%u words=%u base=0x%x hp_addr=0x%x tp_addr=0x%x\n"`。级别检查通过后才求值 `get32()`。
- `kernel/drivers/net/wireless/wcn7850/wcn7850_rx.c:413` · `kinfo` · `"[SURFACE-WCN] HTT RX ring=%u shared host_%s=%u rc=%d device_%s=%u rc=%d\n"`。级别检查通过后才求值 `get32()`。
- `kernel/drivers/net/wireless/wcn7850/wcn7850_wmi.c:415` · `kinfo` · `"[SURFACE-WCN] WMI hardware-mode response tlv=0x%x first_word=0x%x\n"`。级别检查通过后才求值 `get32()`。
- `kernel/drivers/spi/geni-qspi.c:181` · `kwarn` · `"[SURFACE-QSPI] GPII %u channel %u command %u: state=%u expected=%u ERR=%#x\n"`。级别检查通过后才求值 `GPI_STATE()`、`readl()`。
- `kernel/drivers/spi/geni-qspi.c:443` · `kwarn` · `"[SURFACE-QSPI] op %#x/%#x failed (%d): SE=%#x GPI=%#x\n"`。级别检查通过后才求值 `readl()`。
- `kernel/drivers/tests/platform_irq_test.c:272` · `kinfo` · `"[PLATFORM-IRQ] live cmdline selects poll=%d\n"`。级别检查通过后才求值 `dw_sdio_poll_forced()`、`bootargs_get()`。
- `kernel/drivers/usb/class/usb_hid.c:284` · `kinfo` · `"[USB-HID] ITE first interrupt report: id=%u fbcon=%d\n"`。级别检查通过后才求值 `fbcon_active()`。
- `kernel/drivers/usb/host/xhci.c:804` · `kerr` · `"[XHCI] state: cmd=0x%x sts=0x%x crcr=0x%llx " "crcr_start=0x%llx cmd_ring=0x%llx dcbaa=0x%llx cfg=0x%x " "hcs2=0x%x sp=%u\n"`。级别检查通过后才求值 `xhci_read32()`、`xhci_read64()`。
- `kernel/drivers/usb/host/xhci.c:816` · `kerr` · `"[XHCI] sp: array=0x%llx dcbaa0=0x%llx first=0x%llx\n"`。级别检查通过后才求值 `xhci_dma_addr()`。
- `kernel/drivers/usb/host/xhci.c:820` · `kerr` · `"[XHCI] event: iman=0x%x erstsz=0x%x erstba=0x%llx " "erdp=0x%llx cycle=%u\n"`。级别检查通过后才求值 `xhci_read_intr0()`、`xhci_read32()`、`xhci_read64()`。
- `kernel/drivers/usb/host/xhci.c:1872` · `kerr` · `"[XHCI] controller did not halt (USBSTS=0x%x)\n"`。级别检查通过后才求值 `xhci_read32()`。
- `kernel/drivers/usb/host/xhci.c:1878` · `kerr` · `"[XHCI] reset did not complete (USBCMD=0x%x)\n"`。级别检查通过后才求值 `xhci_read32()`。
- `kernel/drivers/usb/host/xhci.c:1883` · `kerr` · `"[XHCI] controller not ready after reset (USBSTS=0x%x)\n"`。级别检查通过后才求值 `xhci_read32()`。
- `kernel/drivers/usb/host/xhci.c:1983` · `kerr` · `"[XHCI] controller did not start (USBSTS=0x%x USBCMD=0x%x)\n"`。级别检查通过后才求值 `xhci_read32()`。
- `kernel/drivers/usb/host/xhci.c:1994` · `kinfo` · `"[XHCI] rings: cmd=0x%llx crcr=0x%llx ev=0x%llx erst=0x%llx " "dcbaa=0x%llx\n"`。级别检查通过后才求值 `xhci_dma_addr()`。
- `kernel/drivers/usb/host/xhci.c:2000` · `kinfo` · `"[XHCI] controller running: slots=%u ports=%u context=%u sts=0x%x " "hcs2=0x%x completion=%s\n"`。级别检查通过后才求值 `xhci_read32()`。
- `kernel/drivers/usb/host/xhci.c:2369` · `kinfo` · `"[XHCI] root port %u PORTSC=0x%x\n"`。级别检查通过后才求值 `xhci_read32()`。
- `kernel/firmware/device.c:235` · `kerr` · `"[FIRMWARE] %s _CRS: %d; continuing\n"`。级别检查通过后才求值 `fw_node_name()`。
- `kernel/firmware/device.c:256` · `kerr` · `"[FIRMWARE] %s IRQ: %d; continuing\n"`。级别检查通过后才求值 `fw_node_name()`。
- `kernel/firmware/device.c:394` · `kerr` · `"[FIRMWARE] %s: depth limit; skipping subtree\n"`。级别检查通过后才求值 `fw_node_name()`。
- `kernel/firmware/device.c:400` · `kerr` · `"[FIRMWARE] %s _STA: %d; skipping node\n"`。级别检查通过后才求值 `fw_node_name()`。
- `kernel/firmware/device.c:407` · `kerr` · `"[FIRMWARE] %s register: %d; failing enumeration\n"`。级别检查通过后才求值 `fw_node_name()`。
- `kernel/firmware/device.c:414` · `kerr` · `"[FIRMWARE] %s children _STA: %d; skipping children\n"`。级别检查通过后才求值 `fw_node_name()`。
- `kernel/firmware/device.c:442` · `kerr` · `"[FIRMWARE] %s next child: %d; continuing\n"`。级别检查通过后才求值 `fw_node_name()`。
- `kernel/firmware/device.c:553` · `kerr` · `"[FIRMWARE] %s: refresh depth limit; skipping subtree\n"`。级别检查通过后才求值 `fw_node_name()`。
- `kernel/firmware/device.c:560` · `kwarn` · `"[FIRMWARE] %s _STA: %d; retaining current device\n"`。级别检查通过后才求值 `fw_node_name()`。
- `kernel/firmware/device.c:566` · `kwarn` · `"[FIRMWARE] %s remove: %d; retained\n"`。级别检查通过后才求值 `fw_node_name()`。
- `kernel/firmware/device.c:578` · `kwarn` · `"[FIRMWARE] %s hot-add: %d\n"`。级别检查通过后才求值 `fw_node_name()`。
- `kernel/firmware/device.c:591` · `kwarn` · `"[FIRMWARE] %s resource refresh: %d; retained\n"`。级别检查通过后才求值 `fw_node_name()`。
- `kernel/firmware/device.c:607` · `kwarn` · `"[FIRMWARE] %s child refresh: %d; continuing\n"`。级别检查通过后才求值 `fw_node_name()`。
- `kernel/firmware/device.c:611` · `kwarn` · `"[FIRMWARE] %s next child: %d; refresh incomplete\n"`。级别检查通过后才求值 `fw_node_name()`。
- `kernel/fs/diskfs/ext4/ext4_namei.c:920` · `kdebug` · `"[EXT4] unlink orphan ino=%u refs=%d vfile_opens=0\n"`。级别检查通过后才求值 `vnode_ref_read()`。
- `kernel/fs/file.c:274` · `kinfo` · `"[UFS-CT-TRACE] snapshot vf=%lu refs=%d mounted=%u deferred=%u token_cap=%u close_state=%u\n"`。级别检查通过后才求值 `refcount_read()`。
- `kernel/fs/file.c:332` · `kinfo` · `"[UFS-CT-TRACE] backend_close begin vf=%lu refs=%d mounted=%u deferred=%u token_cap=%u close_state=%u\n"`。级别检查通过后才求值 `refcount_read()`。
- `kernel/fs/vfs.c:927` · `kinfo` · `"[UFS-CT-TRACE] finalize_enter vf=%lu refs=%d mounted=%u deferred=%u token_cap=%u\n"`。级别检查通过后才求值 `vfile_ref_read()`。
- `kernel/fs/vfs.c:950` · `kinfo` · `"[UFS-CT-TRACE] finalize_deferred vf=%lu err=%d refs=%d mounted=%u state=%u\n"`。级别检查通过后才求值 `vfile_ref_read()`。
- `kernel/fs/vfs/file.c:771` · `kinfo` · `"[SYNC] File data result=%d elapsed_ms=%llu\n"`。级别检查通过后才求值 `timer_get_ticks()`。
- `kernel/fs/vfs/file.c:784` · `kinfo` · `"[SYNC] Filesystem %s result=%d elapsed_ms=%llu\n"`。级别检查通过后才求值 `timer_get_ticks()`。
- `kernel/fs/vfs/file.c:796` · `kinfo` · `"[SYNC] Complete elapsed_ms=%llu\n"`。级别检查通过后才求值 `timer_get_ticks()`。
- `kernel/mm/fault.c:262` · `kerr` · `"[SHFAULT] cache_get failed pid=%d va=0x%lx fd=%d idx=%lu\n"`。级别检查通过后才求值 `proc_current()`。
- `kernel/mm/fault.c:271` · `kerr` · `"[SHFAULT] fill failed pid=%d va=0x%lx fd=%d idx=%lu\n"`。级别检查通过后才求值 `proc_current()`。
- `kernel/mm/fault.c:281` · `kerr` · `"[SHFAULT] bad pfn pid=%d va=0x%lx fd=%d idx=%lu pfn=%lu\n"`。级别检查通过后才求值 `proc_current()`。
- `kernel/mm/fault.c:293` · `kerr` · `"[SHFAULT] map failed pid=%d va=0x%lx fd=%d idx=%lu r=%d\n"`。级别检查通过后才求值 `proc_current()`。
- `kernel/mm/fault.c:704` · `kwarn` · `"[SEG-SHADOW] va=0x%lx: mapping [0x%lx,0x%lx) off=0x%lx shared=%d " "file=%lu says kind=%u, but the page tables name " "[0x%lx,0x%lx) off=0x%lx kind=%u shared=%d file=%lu%s\n"`。级别检查通过后才求值 `mm_seg_kind()`、`mm_seg_shared()`。
- `kernel/mm/oom.c:284` · `kerr` · `"[OOM] Killing pid=%d name=%s oom_score_adj=%d free_frames=%lu\n"`。级别检查通过后才求值 `pfa_free_count()`。
- `kernel/proc/fork.c:244` · `kinfo` · `"[PROC] clone mm ready: child=%d rss=%lu vm=%lu\n"`。级别检查通过后才求值 `mm_rss_get()`。
- `kernel/proc/proc.c:811` · `kinfo` · `"[PROC] user task pid=%d entry=0x%lx sp=0x%lx trap_sp=0x%lx\n"`。级别检查通过后才求值 `TRAP_CTX_SP()`。
- `kernel/proc/task.c:50` · `kinfo` · `"[PT] %s va=0x%lx root=%p root_pa=0x%lx\n"`。级别检查通过后才求值 `arch_make_addr_space_token()`。

## 故障诊断（66 条）

这些调用位于异常转储、panic、内存一致性检查或日志写入器自身的故障路径，沿用原有诊断入口。致命故障的最小摘要由下文的控制台路径输出。

- `kernel/arch/loongarch64/platform/arch_hooks.c:26` · `kerr` · `" regs: r%d=0x%lx r%d=0x%lx r%d=0x%lx r%d=0x%lx\n"`。架构 trap 寄存器转储，保持现有故障打印路径。
- `kernel/arch/loongarch64/platform/arch_hooks.c:31` · `kerr` · `" regs: r30=0x%lx r31=0x%lx\n"`。架构 trap 寄存器转储，保持现有故障打印路径。
- `kernel/arch/x86_64/platform/firmware.c:235` · `kerr` · `"[ACPI-POWER] poweroff failed: %d; halting\n"`。ACPI 关机失败后的终止诊断，也可能由 panic 的固件关机路径触发。
- `kernel/core/klog_disk.c:175` · `kerr` · `"[LOG] CURRENT write incomplete: %d/%d\n"`。日志写入器自身的故障诊断，相关写入路径也会在 panic 刷盘时执行。
- `kernel/core/klog_disk.c:307` · `kerr` · `"[LOG] journal write incomplete: %d/%lu\n"`。日志写入器自身的故障诊断，相关写入路径也会在 panic 刷盘时执行。
- `kernel/core/trap.c:65` · `kerr` · `" regs: ra=0x%lx sp=0x%lx tp=0x%lx status=0x%lx\n"`。异常上下文的寄存器、回溯和页表转储。和 trap 的直出摘要一起保留。
- `kernel/core/trap.c:70` · `kerr` · `" regs: a0=0x%lx a1=0x%lx a2=0x%lx a3=0x%lx\n"`。异常上下文的寄存器、回溯和页表转储。和 trap 的直出摘要一起保留。
- `kernel/core/trap.c:75` · `kerr` · `" regs: a4=0x%lx a5=0x%lx a7=0x%lx\n"`。异常上下文的寄存器、回溯和页表转储。和 trap 的直出摘要一起保留。
- `kernel/core/trap.c:83` · `kerr` · `" backtrace:\n"`。异常上下文的寄存器、回溯和页表转储。和 trap 的直出摘要一起保留。
- `kernel/core/trap.c:84` · `kerr` · `" [%d] pc="`。异常上下文的寄存器、回溯和页表转储。和 trap 的直出摘要一起保留。
- `kernel/core/trap.c:86` · `kerr` · `"\n"`。异常上下文的寄存器、回溯和页表转储。和 trap 的直出摘要一起保留。
- `kernel/core/trap.c:90` · `kerr` · `" [%d] pc="`。异常上下文的寄存器、回溯和页表转储。和 trap 的直出摘要一起保留。
- `kernel/core/trap.c:92` · `kerr` · `"\n"`。异常上下文的寄存器、回溯和页表转储。和 trap 的直出摘要一起保留。
- `kernel/core/trap.c:103` · `kerr` · `" pte=%p value=0x%lx\n"`。异常上下文的寄存器、回溯和页表转储。和 trap 的直出摘要一起保留。
- `kernel/core/trap.c:119` · `kerr` · `" leaf: base=0x%lx pa=0x%lx pfn=%lu flags=0x%lx " "frame_flags=0x%x refs=%u order=%u\n"`。异常上下文的寄存器、回溯和页表转储。和 trap 的直出摘要一起保留。
- `kernel/core/trap.c:124` · `kerr` · `" page_words: %08x %08x %08x %08x\n"`。异常上下文的寄存器、回溯和页表转储。和 trap 的直出摘要一起保留。
- `kernel/core/trap.c:129` · `kerr` · `" va_words: %016lx %016lx %016lx %016lx\n"`。异常上下文的寄存器、回溯和页表转储。和 trap 的直出摘要一起保留。
- `kernel/core/trap.c:134` · `kerr` · `" mm: brk=0x%lx start_brk=0x%lx stack=[0x%lx,0x%lx)\n"`。异常上下文的寄存器、回溯和页表转储。和 trap 的直出摘要一起保留。
- `kernel/core/trap.c:139` · `kerr` · `" vma=[0x%lx,0x%lx) flags=0x%lx pte_flags=0x%lx file=%lu off=0x%lx\n"`。异常上下文的寄存器、回溯和页表转储。和 trap 的直出摘要一起保留。
- `kernel/core/trap.c:147` · `kerr` · `" vma_file=%s\n"`。异常上下文的寄存器、回溯和页表转储。和 trap 的直出摘要一起保留。
- `kernel/core/trap.c:152` · `kerr` · `" vma=<none> (mmap=%p, total_vm=%lu)\n"`。异常上下文的寄存器、回溯和页表转储。和 trap 的直出摘要一起保留。
- `kernel/core/trap.c:156` · `kerr` · `" [%d] [0x%lx,0x%lx)\n"`。异常上下文的寄存器、回溯和页表转储。和 trap 的直出摘要一起保留。
- `kernel/core/trap.c:166` · `kerr` · `" [PFN] fault va=0x%lx -> pa=0x%lx pfn=%lu\n"`。异常上下文的寄存器、回溯和页表转储。和 trap 的直出摘要一起保留。
- `kernel/core/trap.c:172` · `kerr` · `" [CONTENT] va=0x%lx first=0x%08x\n"`。异常上下文的寄存器、回溯和页表转储。和 trap 的直出摘要一起保留。
- `kernel/core/trap.c:181` · `kerr` · `" [PFN] vmo va=0x%lx -> pa=0x%lx pfn=%lu\n"`。异常上下文的寄存器、回溯和页表转储。和 trap 的直出摘要一起保留。
- `kernel/core/trap.c:215` · `kerr` · `" [REF-EXEC] va=0x%lx pte_flags=0x%lx pte=%p value=0x%lx\n"`。异常上下文的寄存器、回溯和页表转储。和 trap 的直出摘要一起保留。
- `kernel/core/trap.c:286` · `kerr` · `"[TRAP] corrupted kernel sp detected"`。异常上下文的寄存器、回溯和页表转储。和 trap 的直出摘要一起保留。
- `kernel/core/trap.c:287` · `kerr` · `"[TRAP] bad_sp=0x%lx sstatus=0x%lx sepc=0x%lx stval=0x%lx"`。异常上下文的寄存器、回溯和页表转储。和 trap 的直出摘要一起保留。
- `kernel/core/trap.c:291` · `kerr` · `"[TRAP] sp beyond direct map end 0x%llx — unmapped region"`。异常上下文的寄存器、回溯和页表转储。和 trap 的直出摘要一起保留。
- `kernel/core/trap.c:296` · `kerr` · `"[TRAP] sp maps to unmanaged physical address 0x%llx"`。异常上下文的寄存器、回溯和页表转储。和 trap 的直出摘要一起保留。
- `kernel/core/trap.c:301` · `kerr` · `"[TRAP] pfn %u sits on buddy free list — " "use-after-free of stack page"`。异常上下文的寄存器、回溯和页表转储。和 trap 的直出摘要一起保留。
- `kernel/core/trap.c:304` · `kerr` · `"[TRAP] pfn %u valid, not on free list"`。异常上下文的寄存器、回溯和页表转储。和 trap 的直出摘要一起保留。
- `kernel/core/trap.c:309` · `kerr` · `"[TRAP] current: pid=%d tgid=%d ppid=%d " "kstack_base=%p kstack=0x%lx state=%d"`。异常上下文的寄存器、回溯和页表转储。和 trap 的直出摘要一起保留。
- `kernel/core/trap.c:314` · `kerr` · `"[TRAP] current: NULL"`。异常上下文的寄存器、回溯和页表转储。和 trap 的直出摘要一起保留。
- `kernel/core/trap.c:317` · `kerr` · `"[TRAP] refusing to save registers through a corrupted stack"`。异常上下文的寄存器、回溯和页表转储。和 trap 的直出摘要一起保留。
- `kernel/core/trap.c:384` · `kerr` · `"[TRAP-STORM] pid=%d pc=0x%lx va=0x%lx cause=%lu count=%u\n"`。异常上下文的寄存器、回溯和页表转储。和 trap 的直出摘要一起保留。
- `kernel/core/trap.c:462` · `kerr` · `" insn@sepc=0x%08x\n"`。异常上下文的寄存器、回溯和页表转储。和 trap 的直出摘要一起保留。
- `kernel/core/trap.c:464` · `kerr` · `" [FAULT-VA] stval=0x%lx\n"`。异常上下文的寄存器、回溯和页表转储。和 trap 的直出摘要一起保留。
- `kernel/core/trap.c:466` · `kerr` · `" [FAULT-PC] sepc=0x%lx\n"`。异常上下文的寄存器、回溯和页表转储。和 trap 的直出摘要一起保留。
- `kernel/core/trap.c:469` · `kerr` · `" [FAULT-A0] a0=0x%lx\n"`。异常上下文的寄存器、回溯和页表转储。和 trap 的直出摘要一起保留。
- `kernel/core/trap.c:474` · `kerr` · `" [FAULT-SP] sp=0x%lx\n"`。异常上下文的寄存器、回溯和页表转储。和 trap 的直出摘要一起保留。
- `kernel/core/trap.c:479` · `kerr` · `" [FAULT-FP] fp=0x%lx\n"`。异常上下文的寄存器、回溯和页表转储。和 trap 的直出摘要一起保留。
- `kernel/core/trap.c:523` · `kerr` · `" insn@sepc=0x%08x\n"`。异常上下文的寄存器、回溯和页表转储。和 trap 的直出摘要一起保留。
- `kernel/core/trap.c:544` · `kerr` · `"User Illegal Instruction: pid=%d sepc=0x%lx stval=0x%lx\n"`。异常上下文的寄存器、回溯和页表转储。和 trap 的直出摘要一起保留。
- `kernel/core/trap.c:552` · `kerr` · `" [CONTENT] sepc=0x%lx pa=0x%lx first=0x%08x\n"`。异常上下文的寄存器、回溯和页表转储。和 trap 的直出摘要一起保留。
- `kernel/core/trap.c:559` · `kerr` · `" insn@sepc=0x%08x\n"`。异常上下文的寄存器、回溯和页表转储。和 trap 的直出摘要一起保留。
- `kernel/core/trap.c:570` · `kerr` · `"TRAP EXCEPTION: scause=0x%lx code=%lu sepc=0x%lx stval=0x%lx\n"`。异常上下文的寄存器、回溯和页表转储。和 trap 的直出摘要一起保留。
- `kernel/core/trap.c:670` · `kerr` · `"\n========== KERNEL PAGE FAULT ==========\n"`。异常上下文的寄存器、回溯和页表转储。和 trap 的直出摘要一起保留。
- `kernel/core/trap.c:671` · `kerr` · `"Kernel failed to access user address. code=%lu\n"`。异常上下文的寄存器、回溯和页表转储。和 trap 的直出摘要一起保留。
- `kernel/core/trap.c:672` · `kerr` · `"pid=%d sepc(ERA)=0x%lx stval(BADV)=0x%lx\n"`。异常上下文的寄存器、回溯和页表转储。和 trap 的直出摘要一起保留。
- `kernel/core/trap.c:683` · `kerr` · `"\n========== KERNEL OOPS ==========\n"`。异常上下文的寄存器、回溯和页表转储。和 trap 的直出摘要一起保留。
- `kernel/core/trap.c:684` · `kerr` · `"Kernel Address Error: code=%lu\n"`。异常上下文的寄存器、回溯和页表转储。和 trap 的直出摘要一起保留。
- `kernel/core/trap.c:685` · `kerr` · `"Faulting PC (ERA): 0x%lx\n"`。异常上下文的寄存器、回溯和页表转储。和 trap 的直出摘要一起保留。
- `kernel/core/trap.c:686` · `kerr` · `"Fault Address (BADV): 0x%lx\n"`。异常上下文的寄存器、回溯和页表转储。和 trap 的直出摘要一起保留。
- `kernel/core/trap.c:689` · `kerr` · `"AArch64 ESR_EL1=0x%lx (EC=0x%lx ISS=0x%lx)\n"`。异常上下文的寄存器、回溯和页表转储。和 trap 的直出摘要一起保留。
- `kernel/core/trap.c:692` · `kerr` · `"Current Task: pid=%d name=%s\n"`。异常上下文的寄存器、回溯和页表转储。和 trap 的直出摘要一起保留。
- `kernel/core/trap.c:695` · `kerr` · `"=================================\n"`。异常上下文的寄存器、回溯和页表转储。和 trap 的直出摘要一起保留。
- `kernel/core/trap.c:700` · `kerr` · `"\n========== KERNEL OOPS ==========\n"`。异常上下文的寄存器、回溯和页表转储。和 trap 的直出摘要一起保留。
- `kernel/core/trap.c:701` · `kerr` · `"Kernel Illegal Instruction at sepc=0x%lx\n"`。异常上下文的寄存器、回溯和页表转储。和 trap 的直出摘要一起保留。
- `kernel/core/trap.c:703` · `kerr` · `"AArch64 ESR_EL1=0x%lx (EC=0x%lx ISS=0x%lx), FAR_EL1=0x%lx\n"`。异常上下文的寄存器、回溯和页表转储。和 trap 的直出摘要一起保留。
- `kernel/core/trap.c:713` · `kerr` · `"KERNEL TRAP: scause=0x%lx sepc=0x%lx stval=0x%lx code=%lu\n"`。异常上下文的寄存器、回溯和页表转储。和 trap 的直出摘要一起保留。
- `kernel/core/trap.c:715` · `kerr` · `"[KTRAP] pid=%d name=%s ra=0x%lx a0=0x%lx\n"`。异常上下文的寄存器、回溯和页表转储。和 trap 的直出摘要一起保留。
- `kernel/core/ubsan.c:109` · `kerr` · `"UBSAN: %s at %s:%u\n"`。UBSan 失败报告，保持故障处理路径。
- `kernel/core/ubsan.c:119` · `kerr` · `"UBSAN: type '%s'\n"`。UBSan 类型元数据转储，保持故障处理路径。
- `kernel/core/ubsan.c:175` · `kerr` · `"UBSAN: type-mismatch at %s:%u (ptr=%p alignment=%u kind=%u)\n"`。UBSan 类型不匹配报告，保持故障处理路径。
- `kernel/mm/pt.c:261` · `kerr` · `"[MCS DEADLOCK] cpu=%u SELF node=%p level=%u " "depth=%u\\n"`。页表锁自死锁，紧接着进入 panic。

## 兼容接口（8 条）

这些条目记录旧宏展开、驱动 SDK 的 `drv_log` 声明与实现，以及用于验证模块拒载的测试探针。

- `kernel/drvmod/framework.c:136` · `drv_log` · `const char *fmt`。驱动 SDK 兼容入口，供现有模块使用。
- `kernel/drvmod/probes/abi_probe.c:29` · `drv_log` · `"abi-probe: LOADED (this must never appear)\n"`。模块 ABI 拒载负例使用 SDK 的基础日志符号作为可加载对照。
- `kernel/include/core/klog.h:160` · `klog` · `KLOG_DEBUG`。旧宏定义为保留的诊断调用提供级别短路和文本前缀。
- `kernel/include/core/klog.h:161` · `klog` · `KLOG_INFO`。旧宏定义为保留的诊断调用提供级别短路和文本前缀。
- `kernel/include/core/klog.h:162` · `klog` · `KLOG_WARN`。旧宏定义为保留的诊断调用提供级别短路和文本前缀。
- `kernel/include/core/klog.h:163` · `klog` · `KLOG_ERR`。旧宏定义为保留的诊断调用提供级别短路和文本前缀。
- `kernel/include/driver-sdk/a20_drv_sdk.h:133` · `drv_log` · `const char *fmt`。驱动 SDK 兼容入口，供现有模块使用。
- `kernel/include/drvmod/drvmod.h:60` · `drv_log` · `const char *fmt`。驱动 SDK 兼容入口，供现有模块使用。

## 绕过普通级别阈值（9 条）

这些调用维持驱动 SDK 的文本写入约定，或供故障注入与回滚失败检查使用。它们保留 `klog_write` 的原有阈值行为。

- `kernel/drvmod/framework.c:143` · `klog_write` · `"%s"`。SDK 的 drv_log 约定直接走 INFO 文本写入，继续接受现有模块传来的格式。
- `kernel/mm/failinject.c:31` · `klog_write` · `"MM_FAILINJECT: stage=%d fired\n"`。故障注入回归标记，保留绕过普通级别阈值的原行为。
- `kernel/mm/vma.c:134` · `klog_write` · `"MM_DONTUNMAP_TEST: injected-vma-allocation-failure split=%u\n"`。故障注入回归标记，保留绕过普通级别阈值的原行为。
- `kernel/mm/vma.c:957` · `klog_write` · `"MM_DONTUNMAP_TEST: split-boundary call=%u vma_start=%p vma_end=%p addr=%p would_allocate=%u\n"`。故障注入回归标记，保留绕过普通级别阈值的原行为。
- `kernel/mm/mremap.c:360` · `klog_write` · `"MM_DONTUNMAP_TEST: injected-failure leaves=%lu\n"`。故障注入回归标记，保留绕过普通级别阈值的原行为。
- `kernel/mm/mremap.c:482` · `klog_write` · `"MM_DONTUNMAP_TXN_TEST: impl=%s phase=%s exact=%d rc=%d\n"`。故障注入回归标记，保留绕过普通级别阈值的原行为。
- `kernel/mm/mremap.c:623` · `klog_write` · `"MM_DONTUNMAP_TXN: rollback failed primary=%d cleanup=%d dst=%p len=%lu\n"`。回滚失败诊断需要绕过普通级别阈值，保留原写入入口。
- `kernel/mm/mremap.c:779` · `klog_write` · `"MM_DONTUNMAP_TXN_TEST: phase=source-presplit-error split=5 rc=%d\n"`。故障注入回归标记，保留绕过普通级别阈值的原行为。
- `kernel/mm/mremap.c:793` · `klog_write` · `"MM_DONTUNMAP_TXN_TEST: phase=source-presplit-error split=6 rc=%d\n"`。故障注入回归标记，保留绕过普通级别阈值的原行为。

## 早期启动、交互和 panic 直接控制台

启动交接、串口交互与终止路径按下列入口保留控制台输出。致命 trap 和 panic 先输出最小摘要，panic 随后尽力写入日志环与已挂载的日志分区。

- `kernel/arch/riscv64/boot/entry.S:225`。安装正式异常向量前，汇编直接向板载 UART 写异常原因、PC 和故障地址。
- `kernel/arch/arm32/boot/entry.S:45`。C 初始化前的可选 PL011 进度标记。
- `kernel/arch/x86_64/boot/uefi/x86_64_loader.c:698`。固件阶段经 EFI 控制台输出失败状态，loader 也可使用 ESP 日志。
- `kernel/arch/aarch64/boot/uefi/aarch64_loader.c:183`。固件阶段的 EFI 控制台和 loader 日志独立于内核。
- `kernel/main.c:221`。架构交接校验先于 klog_init。该阶段的 fatal handoff 继续进入 panic 直出。
- `kernel/arch/x86_64/boot/context.c:16`。非法 framebuffer 或平台交接数据，由早期 panic 输出。
- `kernel/arch/aarch64/boot/context.c:122`。不兼容的 EFI loader 或内存 handoff，由早期 panic 输出。
- `kernel/core/uart_cmdline.c:110`。串口命令行属于启动交互，提示需要直接写控制台。
- `kernel/core/trap.c:58`。致命 trap 先输出原因、CPU、PC 和故障地址，再进入常规异常转储。
- `kernel/core/trap.c:278`。坏栈通过紧急栈先输出简短故障摘要。
- `kernel/core/panic.c:41`。横幅、CPU、调用地址与原因先直出，再尝试写环。
- `kernel/core/panic.c:57`。递归 panic 和次核进入时保持短直出。
- `kernel/core/panic.c:122`。固件关机或停机提示保留直出。
