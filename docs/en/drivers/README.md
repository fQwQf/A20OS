# A20OS Driver Documentation

This portal serves two kinds of developers: those implementing a specific hardware driver and those maintaining the common driver framework. Build a shared understanding of objects and lifecycle first, then follow the required bus, device class, and execution paths.

## Start Here

| Your Task | Reading and Implementation Path |
|---|---|
| Develop a specific driver | [Architecture Overview](guide/core-model.md#架构与开发入口) -> [First Driver](guide/getting-started.md) -> target bus/device class -> [Testing and Submission](meta/testing-and-submission.md) |
| Develop an async DMA/GPU/accelerator backend | Follow the path above, then read [Request and Queues](guide/request-queues.md) to reuse native memory, fences, and fallible stop |
| Improve interfaces or core mechanisms | [Core Model](guide/core-model.md) -> [Framework Maintenance and Extension](guide/framework-development.md) -> [Runtime Contracts](guide/runtime-contracts.md) and [Lock Order](guide/lock-order.md) |
| Check driver support scope | Consult the device class chapters and [1.0 Common PC and QEMU Driver Scope](meta/v1-pc-qemu-scope.md) |

The framework is organized by discovery, binding, protocol, resource, execution, and deployment. Traditional device classes and classless services share the native binding model; Linux ABI and Native ABI sit at the consumer adapter boundary. The complete synchronous skeleton is maintained only in the core model, the asynchronous skeleton is maintained only in the request queue guide, and the getting-started guide links to them step by step.

The general implementations are located in `kernel/drivers/`, with core runtime pieces organized under `kernel/drivers/{core,dma,udriver,firmware,iommu,platform,tests}/`, common headers unified under `kernel/include/drivers/` (`core/`, `dma/`, `udriver/`, `firmware/`, `iommu/`, `platform/`, `tests/`, `rtc/`, etc.), board-specific adaptations under `kernel/arch/<arch>/boards/`, loadable .a20drv module wrappers under `kernel/drvmod/modules/`, and optional probe modules under `kernel/drvmod/probes/` (gated by `DRIVER_PROBES`). The full profile does not collect device drivers using class-based directories as a wildcard: `tools/mk/driver-sources.mk` collects the explicit core/bus substrate, while generic kernel services and embedded device implementations use explicit source code listings; generic device packages follow architecture-specific lists in `driver-modules.mk`.

## Classification Navigation

### I. Getting Started and Mechanisms (How to Write Drivers)

| Document | Description |
|---|---|
| [Developing Your First Driver from Scratch](guide/getting-started.md) | Starting with a PCI network card template, going through creation, registration, building, and debugging |
| [Installable Kernel Drivers](guide/kernel-modules.md) | Loadable kernel modules (drvmod), framework export APIs, DriverStore, and migration states |
| [Driver Deployment Profiles](guide/deployment-profiles.md) | Generic architecture module lists, embedded static code bases, Early/Runtime DriverStore |
| [Boot and Hardware Discovery](../dev/boot-model.md) | Handover phases, DT/ACPI/static providers, device graphs, resources, and dependencies |
| [x86 Hardware Driver Reuse](guide/x86-hardware-reuse.md) | Code ownership, hardware matching, upstream service boundaries, and porting verification |
| [Core Devices and Driver Models](guide/core-model.md) | Full architecture, native endpoint/protocol, ownership, and probe/remove lifecycle |
| [Framework Maintenance and Extension](guide/framework-development.md) | Source map, extension points, public contracts, protocol/module ABI, and validation choices |
| [Hotplugging and Plug and Play](guide/hotplug-and-pnp.md) | USB/PCI runtime discovery, ADD/REMOVE lifecycle, and driver writing requirements |
| [Device Class Interfaces](guide/device-classes.md) | Various operations, units, return values, and blocking semantics |
| [Buses and Platforms](guide/bus-and-platform.md) | Platform devices, board-level resources, MMIO/IRQ |
| [PCI and VirtIO](guide/pci-and-virtio.md) | PCI IDs, BARs, ECAM, VirtIO transport |
| [Runtime Contracts](guide/runtime-contracts.md) | MMIO, IRQ, DMA, locking, timeouts |
| [Native Requests and Queues](guide/request-queues.md) | Admission, dependencies, cancellation, IRQ completion, task retirement, shared workers, and fallible stop |
| [Native Driver Runtime](guide/native-runtime.md) | Execution stop, resource ownership, page-level DMA, fences, workqueues, firmware, and validation boundaries |
| [Driver Lock Order Contracts](guide/lock-order.md) | Rules for nesting locks |

### II. Device Class Chapters (By Hardware Category)

| Document | Description |
|---|---|
| [Input Subsystem](classes/input.md) | `/dev/event0` mux, vinput.a20drv module, evdev ioctl interface, dual-resident coordination |
| [Virtio-Console Memory Configuration](classes/virtio-console.md) | Throughput/low-memory presets, queue and buffer configurations, DMA memory budgeting |
| [Display/Framebuffer](classes/display.md) | Framebuffer and GPU drivers |
| [3D Graphics Acceleration Stack](../graphics/3d-graphics.md) | virtio-gpu virgl 3D: principles, interfaces, implementation, and user-space integration |
| [Physical Hardware GPU Development](../graphics/real-hardware-gpu.md) | First Phoenix target, native infrastructure, upstream reuse, and staged acceptance |
| [Audio Subsystem](classes/audio.md) | Audio classes, UAPI, and Intel HDA PCM |
| [USB Subsystem Design](classes/usb-design.md) | USB protocol stack and HID/storage classes |
| [User Space and devfs](classes/userspace-and-devfs.md) | Bridging from classes to `/dev` |

### III. Status and Processes

| Document | Description |
|---|---|
| [Initial Driver Architecture Audit Closeout](meta/architecture-audit-closeout.md) | Itemized closeout status of initial audit checklist, code evidence, and retained boundaries |
| [Documentation Scope and Consistency](meta/documentation-consistency.md) | Cross-page shared conventions, authoritative portals, and historical record boundaries |
| [Building, Testing, and Submission](meta/testing-and-submission.md) | Compilation matrix, failure cleanup, and submission evidence |

### IV. Platform and Hybrid Kernel References

| Document | Description |
|---|---|
| [VirtualBox Driver Discovery Chain](../platforms/virtualbox.md) | VirtualBox x86/ARM platform drivers |
| [Dual-Placement Driver Framework](../hybrid-kernel/04-dual-placement.md) | Kernel/user-space dual-resident drivers and ownership arbitration |
| [Hybrid Kernel Mechanisms](../hybrid-kernel/01-mechanisms.md) | Core mechanisms of hybrid kernels |

## Documentation Consistency

Current guides, device chapters, and architecture/boot/graphics/status pages use the same binding, request, and teardown terminology. Documentation division of labor, shared conventions, and distinguishing historical verification records are centralized in [Documentation Scope and Consistency](meta/documentation-consistency.md). Device classes no longer maintain separate legacy probe/remove templates.

## Reading Conventions

The core model explains what objects exist and why teardown behaves as it does; the getting-started page shows what to implement first and how to wire builds and consumers; runtime and request guides provide exact contracts; device-class chapters explain data units and subsystem semantics. You do not need to read every document before writing your first driver.

Declarations and structures follow current source code, and document skeletons omit specific hardware protocols. Unimplemented sample I/O does not report success; callable interfaces, verified platforms, and remaining hardware work are recorded separately in status documents.

## Related documentation

- VirtualBox user manual: For ARM64, see [../platforms/virtualbox-aarch64.md](../platforms/virtualbox-aarch64.md); for x86_64, see [../platforms/virtualbox-x86_64.md](../platforms/virtualbox-x86_64.md).
- Testing guidelines: See [../testing-gates.md](../testing-gates.md).
