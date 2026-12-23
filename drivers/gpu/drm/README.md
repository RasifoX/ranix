# Ranix DRM (stage 0)

`/dev/dri/card0` (226:0) and `/dev/dri/renderD128` (226:128) with the Linux DRM uAPI,
so libdrm, modetest, Mesa's GBM (kms_swrast) and KMS compositors can talk to Ranix.
Clean-room: the uAPI structs and numbers match Linux `include/uapi/drm` (they are the
ABI); the code is Ranix's own.

| file | what |
|---|---|
| `drm_uapi.h` | ioctl numbers, structs, constants (checked against Linux headers with static asserts) |
| `drm_core.c` | device nodes, dispatcher, per-open state, GEM/dumb, mmap, PRIME (dma-buf fds) |
| `drm_fence.h`, `drm_fence.c` | "this piece of GPU work has ended": fences, timelines, sync_file. `drm_fence.h` says how a driver uses them |
| `drm_syncobj.c` | syncobjs, binary and timeline, on those fences |
| `drm_kms.c`  | one CRTC/encoder/connector, primary + cursor plane, scanout (copy or flip), vblank, a flip's wait for the drawing |
| `drm_sysfs.c`| `/sys/dev/char/226:*`, `/sys/class/drm/*`, the PCI device directory libdrm reads |

Hooks outside this directory: `drm_init()` after `fbdev_init()` in `kernel/main.c`,
`/sys/dev` and `/sys/class/drm` in `kernel/fs/sysfs.c`, the sources in `Makefile`.

## ioctls
VERSION, GET_UNIQUE, SET_VERSION, GET_MAGIC, AUTH_MAGIC, SET/DROP_MASTER, GET_CAP,
SET_CLIENT_CAP (UNIVERSAL_PLANES, STEREO_3D, ASPECT_RATIO; ATOMIC is refused so clients
use legacy KMS), GEM_CLOSE, GEM_FLINK, GEM_OPEN, PRIME_HANDLE_TO_FD, PRIME_FD_TO_HANDLE,
WAIT_VBLANK (blocking and event), CRTC_GET_SEQUENCE, CRTC_QUEUE_SEQUENCE,
MODE_GETRESOURCES, GETCRTC, SETCRTC, CURSOR, CURSOR2, GET/SETGAMMA (size 0), GETENCODER,
GETCONNECTOR, GETPROPERTY, SETPROPERTY, OBJ_GETPROPERTIES, OBJ_SETPROPERTY, GETPROPBLOB,
CREATE/DESTROYPROPBLOB, GETFB, GETFB2, ADDFB, ADDFB2 (LINEAR and the tilings the driver lists), RMFB, CLOSEFB,
PAGE_FLIP (+EVENT, +ASYNC where the display back end can), DIRTYFB, CREATE_DUMB, MAP_DUMB, DESTROY_DUMB, GETPLANERESOURCES,
GETPLANE, SETPLANE, SYNCOBJ_CREATE/DESTROY/HANDLE_TO_FD/FD_TO_HANDLE/WAIT/RESET/SIGNAL,
SYNCOBJ_TIMELINE_WAIT/QUERY/TRANSFER/TIMELINE_SIGNAL. MODE_ATOMIC answers EOPNOTSUPP.
dma-buf fds: mmap, lseek(SEEK_END) = size, DMA_BUF_IOCTL_SYNC, EXPORT/IMPORT_SYNC_FILE.
Properties: connector DPMS, non-desktop; plane type. Formats XRGB/ARGB/XBGR/ABGR8888, RGB565.

## Memory and locks
- A mapping through the card is one of a file of the buffer's own (`mmap_file` in `vfs_fops_t`), and holds
  the buffer: through fork, mremap and a munmap of a part, after GEM_CLOSE and after the card fd is closed.
  It holds the open card too, as any mapping holds its file: the screen stays the program's until it is gone.
- `drm_lock` covers the driver's state. No user memory is touched under it: a program may give the address
  of a card mapping. A handler gets its fixed-size argument copied in and out by the dispatcher, reads
  arrays with `drm_fetch()` (which gives the lock up for that) and answers through `drm_give()`.
- Who waits for the GPU takes a reference to a fence and sleeps without `drm_lock`. (Room in a full
  command queue is waited for with it: every other sender needs that room as well.)

## Display
No modeset on real hardware: the CRTC keeps the mode the firmware (GOP) set; SETCRTC accepts
only that size. A virtio-gpu (below) lists sizes and switches between them.

`drm_kms.c` is generic: it knows no hardware. A display back end (`drm_display_t` in
`drm_priv.h`; `i915/intel_display.c` and `virtio/virtio_gpu.c`) supplies the vblank counter, the
direct flip and the per-tick hook; without one KMS copies and keeps a 60 Hz clock.

- **copy** (every machine with a firmware framebuffer): the client buffer is copied into
  the firmware framebuffer through a write-combining mapping. A page flip waits until
  the beam enters vertical blank (PIPEDSL >= vdisplay) and copies top-down; the copy
  (~1.5 ms for 1366x768) outruns the beam, so the frame does not tear. The flip event
  carries the sequence and time of that vblank. The cursor is drawn in software.
  Elsewhere (no Intel registers) flips complete on a 60 Hz software clock.
- **flip** (Intel Gen9, on by default; `ranix.drmcopy` on the command line or
  `echo 0 > /sys/class/drm/ranix_flip` turns it off): the buffer's pages are written into a GGTT window at the top of the GGTT
  (PTE = phys | present, 256 KiB-aligned, then `GFX_FLSH_CNTL`), CPU caches are flushed
  (clflush), and `PLANE_STRIDE`/`PLANE_SURF` of the plane the firmware enabled are written;
  the hardware latches at the next vblank and the flip completes when `PLANE_SURFLIVE`
  reads the new address (checked from the 1 ms tick). A visible cursor, another size,
  format or a stride the plane cannot take falls back to copy. When the client goes away
  the last image is copied to the firmware buffer and the plane is pointed back at it.
  Correctness was checked with the pipe CRC (`PIPE_CRC_CTL`/`PIPE_CRC_RES_1`): the same
  image flipped and copied gives the same CRC.
- Vblank counter: `PIPE_FRMCOUNT`; timestamps from CLOCK_MONOTONIC, corrected by the
  scanline. Registers per the Kaby Lake PRM Vol 2c.

`/sys/class/drm/ranix_flip` reads `0|1` and a line of state (plane registers, pending
flip, GGTT PTEs, pipe CRC). Writing `t` (root, no client on screen) runs a self-test that
shows the firmware image through the GGTT window from the firmware's pages and from a RAM
copy, then black three ways, and logs the pipe CRCs (they must match); it leaves the
firmware buffer black. Writing `l` checks how framebuffers in tiled layouts are taken and read; it needs no
card and touches no screen.

A framebuffer may be in any layout that the driver of its buffer lists (`tilings` in `drm_driver_t`). A back
end that cannot scan it out says so in `flip`, and the picture is copied, tile by tile, like any other.

A PAGE_FLIP returns at once, also when the buffer is still being drawn: the `drm_flip` thread puts it up when
the fence of the last write ends (`echo 2 > /sys/class/drm/ranix_flip` makes KMS wait like this on a device
that keeps the order itself). A second flip meanwhile is EBUSY; a framebuffer that is removed or a client
that goes takes its waiting flip along; work that failed ends its fence too. DIRTYFB returns at once too:
where the picture is copied to the screen, `drm_flip` copies it when the drawing is done. SETCRTC and SETPLANE
return with the picture on the screen, so they sleep until then, and are refused (EACCES) when the card has
another master by the time they wake. The cursor calls wait for no drawing.

While a client's buffer is on screen the kernel text console is switched to graphics mode
(as KDSETMODE does) and restored when the CRTC goes off.

## virtio-gpu (`virtio/`, VMs)
QEMU `-device virtio-gpu-pci`, `-device virtio-gpu-gl-pci` (3D) or `-vga virtio`: the first back end
probed; it needs no firmware framebuffer. Spec: OASIS virtio 1.3 §5.7, over the modern virtio-PCI
transport in `drivers/virtio/virtio_pci.c`.

| file | what |
|---|---|
| `vgpu_queue.c` | the control queue: commands in flight up to the ring's size, fences, answers by MSI-X interrupt (the tick without one), who rings the doorbell |
| `vgpu_3d.c` | the virtgpu uAPI over virgl: contexts, resources, transfers, EXECBUFFER, WAIT, capsets |
| `virtio_gpu.c` | modes, scanout, flips, cursor |

- Modes: the host's size (GET_DISPLAY_INFO, re-read when the host window changes) preferred,
  the current one, then common sizes up to 2560x1600. SETCRTC to any listed size switches.
- KMS's copy target is a RAM "shadow" resource; what KMS copies there is sent with
  TRANSFER_TO_HOST_2D + RESOURCE_FLUSH (the `damage` hook).
- Flip: a dumb buffer becomes a resource (its own pages, ATTACH_BACKING) on first flip, in 3D when
  it is made: there programs name it by number (RESOURCE_INFO), so it keeps that one. Each flip
  sends the pixels, SET_SCANOUT and RESOURCE_FLUSH. It lands when the host has processed
  the flush; KMS's 60 Hz clock paces completions. DIRTYFB on the front buffer sends the clips.
- Cursor: up to 64x64 on the host's cursor queue (UPDATE/MOVE_CURSOR), so it stays on while
  buffers are flipped; bigger ones are drawn by KMS.
- 3D (`virtio-gpu-gl-pci`): Mesa's virgl driver, unmodified, on `/dev/dri/renderD128` and `card0`. Every
  open file has a host context. A buffer drawn in 3D is a resource already and its flip sends no pixels; a flip
  lands when the host has shown the one before it: there is no refresh to wait for, and one picture can be drawn
  while another is on its way. EXECBUFFER and the transfers return when the command is queued; WAIT, fence
  fds, a dma-buf's poll and flips wait for its fence. Command streams go to the host as they are: it checks
  them against the context. Sizes, handles and boxes are checked here. No blobs, no CONTEXT_INIT.
- Without 3D, at a host that has none or with `virtio_gpu.virgl=off` on the command line, the card is the 2D
  display alone: no calls of its own, no context, no interrupt (the tick takes the answers), no doorbell thread.
- The doorbell, in 3D: QEMU handles it on the calling CPU, behind a lock it also draws under, which can take
  milliseconds. So a kernel thread (`virtio_gpu`) rings while the host has work of ours that it has not
  answered; an idle host is rung by the caller. `/sys/class/drm/ranix_flip` counts both.
- `ranix_flip` shows `virtio-gpu mode= pref= screen= res= flips= damages= cursor= err=` and in 3D
  `3d=virgl sent= rings= by_thread= ring_us=mean/longest irqs= fences=`.
- Tests: `userspace/test_virtio_gpu.c` (`c-virtio-gpu`; the suite VM has `TEST_GPU`, `make test TEST_GPU=` runs
  it on the firmware framebuffer), `test_virgl.c` (`c-virgl`; the suite's card has no 3D, so there it checks
  the refusal; `TEST_GPU='-device virtio-gpu-gl-pci -display egl-headless'` runs it all).

## Measured on Casper (i5-7200U, HD 620, 1366x768 eDP, 2026-11-08)
- copy: 300 flips at 16.67 ms (60.0 fps), worst 17.3 ms; PAGE_FLIP blocks until the vblank
  it lands in (~16.6 ms, by design). The full-frame copy itself is ~1.5 ms (WC mapping;
  through the kernel's UC console mapping it was ~50 ms, 18 fps).
- flip: 300 flips at 16.67 ms (60.0 fps), worst 17.3 ms; PAGE_FLIP returns in 0.5 ms
  (CLFLUSHOPT of 4 MiB; with CLFLUSH it was 6 ms).
- modetest -v: 60.0 Hz in both modes. Pipe CRC equal for the same image copied and
  flipped (flat colours, per-page stripes, console text through the GGTT window).
- QEMU (no Intel, software vblank): the suite test passes, flips paced at 60 Hz.

## Tests
`userspace/test_drm.c` (in the suite as `c-drm`; prints OK when there is no card):
caps, resources, planes and properties, dumb buffers, SETCRTC, 30 page flips with events
(pacing checked), WAIT_VBLANK, cursor, DIRTYFB, PRIME export/mmap/import (card and
render node), flink, syncobj and sync_file, RMFB. `test_drm -v N` animates for N
seconds and prints the frame rate; `test_drm -h N` holds a still image.
`test_drmargs.c`: every call with its arguments in card memory that was never touched, and with bad addresses.
`test_drmmap.c`: a mapping outlives the handle, the card fd and a fork; its memory comes back.
`test_virgl.c`: 3D by raw ioctls (skipped without it): what Mesa's virgl driver does, what is refused, many programs
at once, showing pictures that are still being drawn, dumb buffers named in what the host draws, a screen that
changes hands. It ran on Linux 6.12 too.
`test_drmsync.c`: many threads on timeline and binary syncobjs, no early and no lost wake-up; what each call
makes of a timeline, and the answers at the edges, as Linux 6.12 gives them.

## Stage 1: i915 on the render engine (`i915/`, in progress)
Linux 6.1.176 i915 parts (MIT, listed in `i915/NOTICE`) over the LinuxKPI shim in
`../linuxkpi`, plus Ranix's own engine/GEM code.

- `ranix_gt.c`: forcewake, PPAT, HWSP, execlists on RCS. Requests are written into
  per-context rings with i915's gen8 emitters, queued, and sent to ELSP one at a time
  on an idle engine (CSB ACTIVE_TO_IDLE). Contexts start restore-inhibited, are freed
  only after the engine parks on a kernel context. A request older than 2 s wedges
  the GT: engine reset (RESET_CTL + GDRST), everything completes with -EIO, the GT
  stays off for the boot; the display never depends on it. Completion: the render
  engine's user and context-switch interrupts arrive as an MSI (a vector from
  `pci_msi_attach`, 0x31 on Casper); waiters sleep on a wait
  queue until the interrupt or, as the fallback, the next 1 ms tick (with the interrupt
  they do not poll: on Casper the round trip is the same, 197 us). With no MSI,
  or after 1000 interrupts in a row without an engine bit, completion is polled.
- `ranix_vm.c`: one 48-bit 4-level PPGTT per open file.
- `ranix_gem.c`: i915 uAPI — GETPARAM, QUERY (engines, memory regions, topology),
  GEM_CREATE(_EXT), PREAD/PWRITE, MMAP_OFFSET, SET_DOMAIN, BUSY, WAIT, SET/GET_CACHING,
  SET/GET_TILING (linear only), MADVISE, GET_APERTURE, CONTEXT_CREATE_EXT (engine map),
  CONTEXT_DESTROY/GETPARAM/SETPARAM, REG_READ (RCS timestamp), GET_RESET_STATS,
  EXECBUFFER2 (softpin, relocations, HANDLE_LUT, BATCH_FIRST, fence array, in/out
  fences — fences it hands out are signaled because it waits for the request first).
  Missing: other engines, VM_CREATE, userptr, real async fences, golden context /
  render state and workaround lists, RC6, tiling.
- Tests: `userspace/test_i915.c` (suite `c-i915`). On Casper: IGT 1.27.1
  gem_exec_basic passes (rcs0-smem), gem_basic 3/3.
- `/sys/class/drm/ranix_gt` (root, 0600): read for engine state and the RPS line;
  write `audit` (read-only check of every GGTT entry), `rps on`, `rps off`,
  `rps max <MHz>`, `irq on|off` (A/B against polling), `spin <us>` (how long a
  waiter polls before sleeping while the interrupt is on, 0-1000, default 0; polled
  without it: 200 us). `/sys/class/drm/ranix_power` (root, 0400): power, temperature,
  GT frequency (ranix_power.c).
- GPU address safety: unused GGTT/PPGTT entries point at a zeroed scratch page,
  and every mapped page must be RAM the page allocator manages.
