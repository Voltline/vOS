# User-space drivers

A device that no kernel driver takes can be driven by an ordinary program. The kernel gives the
program the device's registers, turns its interrupts into port messages ([ports.md](ports.md)), and
hands out DMA memory; when the program goes away, the kernel resets the device before the memory is
used again. The first such driver is `vrngd`, for the VirtIO entropy device.

## Devices

Every VirtIO-MMIO slot holding a device that no kernel driver found appears as
`/dev/drv/virtio-<kind><n>`: `virtio-rng0`, `virtio-console0`, or `virtio-<id>-<n>` for types
without a name. The nodes belong to root, mode 0600, and one process at a time may have a node open:
a second `open()` fails with `EBUSY`. Closing the last descriptor of the open file turns the
interrupt off, resets the device (status 0), and then drops the device's references to its DMA
memory.

Requests are `ioctl()`s on the open node (`<vos_drv.h>`):

| Request | Argument | What |
| --- | --- | --- |
| `UDRV_INFO` | `struct udrv_info` out | Bus (1: VirtIO-MMIO), device and vendor id, transport version (1 legacy, 2 modern), slot, interrupt line, bytes of registers, page size |

| `UDRV_READ` | `struct udrv_reg` in/out | Read `width` (1, 2, 4) bytes at `offset`, a multiple of `width`, below `reg_size` |
| `UDRV_WRITE` | `struct udrv_reg` in | Write them; the kernel orders earlier stores to DMA memory before the register write |
| `UDRV_IRQ` | `struct udrv_irq` in | Post message `id` to the send right `port_fd` on each interrupt; `port_fd` -1 stops |
| `UDRV_DMA` | `struct udrv_dma` in/out | `size` bytes of zeroed, physically contiguous memory: `phys` is its bus address, `fd` a descriptor to `mmap()` with `MAP_SHARED`; at most 16 MiB a device |

Registers go through requests rather than a mapping because on AArch64 QEMU places 32 VirtIO slots
of 512 bytes in a few pages: mapping one device's page would hand out its neighbours. Devices with a
page of their own can be mapped later without changing the requests.

`reg_size` is the window the device really decodes: 0x200, the registers (0x100) and the
configuration space after them. A slot can be further apart than that (0x1000 on RISC-V) and the
device answers nothing in between, so a read there would fault in the kernel. Every offset below
`reg_size` can be read, and an offset at or above it is `EINVAL`, wrapping offsets included.

**Interrupts.** The kernel's handler acknowledges the VirtIO interrupt (`InterruptStatus` into
`InterruptACK`), so a slow driver cannot cause an interrupt storm, and posts a short message: word 0
holds the status bits ORed together, word 1 the number of interrupts. The message is preallocated
and queued at most once; interrupts that arrive before the driver receives it fold into it. The post
counts as a sender of the port while it is attached.

**DMA memory** stays the device's while the device is open, even after the driver closes the
descriptor or unmaps it, since the device may still write to it; the pages go back after the reset.
They are shared mappings, so `fork()` does not copy them and swap does not take them.

## Starting a driver

launchd starts a driver when its device exists: a service with `condition_path` naming the node.

```
name=vrngd
exec=/usr/sbin/vrngd
keepalive=yes
condition_path=/dev/drv/virtio-rng0
```

## vrngd

`vrngd` (`user/apps/vrngd.c`) sets up queue 0 of the entropy device in three pages of DMA memory (the
legacy layout, which both transports accept), offers eight 256-byte buffers at a time, and waits for
its interrupts on a private port. It mixes the device's first 64 bytes into the kernel's pool through
`/dev/random`, then answers on `/run/vrng.port`: a message of id 1 holding a `uint32_t` count gets
that many bytes (at most 4096) in reply.

`drv_test service` checks vrngd's answers and that it holds the device alone; `drv_test device`
stops vrngd and checks the requests themselves. Both run in the smoke tests' kernel group, whose
QEMU has `-device virtio-rng-device` (as does `make run`).

## Later

Interrupt lines of devices that are not VirtIO (masked until the driver acknowledges), register
mappings where a device has whole pages, PCI devices, and an IOMMU to confine DMA.
