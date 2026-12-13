# GPU

How a container uses the Mac's GPU (since 0.4.0). Items are marked **Implemented** or
**Planned**.

## Enabling the GPU per container

`docker run --gpus all`, `docker run --device /dev/dri` and
`docker run --device /dev/dri/renderD128` each give the container `/dev/dri/renderD128`. Without
one of these there is no `/dev/dri` and the renderer never starts. `--privileged` alone does not
enable the GPU.

- In the Docker API, dockless accepts entries in `HostConfig.DeviceRequests` with `gpu` in any
  set of `Capabilities` and either a `Count` of -1 or a positive number, or nonempty
  `DeviceIDs`. `Driver` can be empty or any name. Any count or IDs give the same single device.
  For `HostConfig.Devices`, dockless checks `PathOnHost` for the two paths above.
- The release zip has `libgfxstream_backend.dylib` and `libvulkan_kosmickrisp.dylib` beside
  `dockless`. From source, `make gpu` puts both in `bin/`. For development,
  `DOCKLESS_GPU=/absolute/path/to/lib` on `dockless serve` changes where it looks. This alone
  does not enable the GPU.
- If either library is missing, container creation fails. `--gpus all` reports
  `could not select device driver "" with capabilities: [[gpu]]` and `--device /dev/dri` reports
  `error gathering device information while adding custom device "/dev/dri": no such file or directory`.
  Startup checks again and fails with `GPU renderer failed to start` if the renderer cannot
  initialize.
- Each container can have 4095 resources in all, blobs included (`MAXRES` is 4096 and ID 0 is
  reserved). Requested blob sizes total at most 4 GiB. Other shared memory totals at most 1 GiB
  after rounding each allocation up to 16 KiB. All limits include resources awaiting release.
  Allocations over a limit return `-ENOMEM`.

## Overview

```
Container (arm64 or x86-64 under FEX)
  App    ─ OpenGL ─ Zink(Mesa) ─┐
  App    ─ Vulkan ─────────────┴─ Mesa's gfxstream driver (libvulkan_gfxstream.so)
                                     │ ioctl, mmap
                                /dev/dri/renderD128 (virtio-gpu render node)
───────────────────────────────────┼──────────────── dockless (the Linux kernel's role)
                                vm/gpu.c ─ vm/gpu_renderer_remote.c
                                                │ socketpair and Mach
───────────────────────────────────────────────┼──── dockless __gpu (child process)
                                vm/gpu_server.c ─ vm/gpu_renderer.c ─ gfxstream(libgfxstream_backend.dylib)
                                                │ replay Vulkan commands
                                           KosmicKrisp (Mesa's Vulkan on Metal, libvulkan_kosmickrisp.dylib)
                                                │
                                              Metal
```

[`make gpu`](../scripts/build-gpu.sh) builds gfxstream and KosmicKrisp for the Mac. With the
KosmicKrisp patches for polygon mode, transform feedback and RGB32 texel buffers, Zink exposes
OpenGL 4.6 in the container.

## The render node (implemented)

- To expose `/dev/dri/renderD128`, dockless builds a tree in a private directory and points
  `/dev/dri`, `/sys/dev/char/226:128`, `/sys/devices/pci0000:00`, `/sys/bus/pci` and
  `/sys/bus/virtio` there (`gpu_path` in vm/gpu_node.c, sys/path.c, sys/overlay.c).
  - stat reports character device 226:128, mode 020666 (sys/identity.c, statx).
  - `/sys/dev/char/226:128` links to
    `/sys/devices/pci0000:00/0000:00:02.0/virtio0/drm/renderD128`. Under it, `device` points to
    `virtio0` through `../..`. Their uevent files contain `DEVNAME=dri/renderD128` and
    `DRIVER=virtio_gpu` respectively.
  - Since `device/subsystem` is virtio, libdrm's `drmGetDevice2` and `drmGetDevices2` look at
    the parent PCI device. They identify virtio-gpu (`1af4:1050`) from
    `PCI_SLOT_NAME=0000:00:02.0` in the parent's uevent and files such as vendor and device.
    Mesa's X11 WSI compares this PCI address with the one gfxstream reports to see whether the
    DRI3 fd refers to the same GPU.
- On open, dockless creates the read end of a pipe and records it as the node (`gpu_open`,
  sys/dispatch.c). Close-on-exec follows the guest's O_CLOEXEC so the fd can survive exec.
  - fstat, newfstatat and statx on the fd and stat on `/proc/self/fd/N` report the same node as
    stat on the path. The pipe's dev and ino identify it. libdrm functions that take an fd use
    fstat. As on Linux, `/proc/<pid>/fd/N` points to `/dev/dri/renderD128`.
  - With SCM_RIGHTS the receiver gets a different host fd from the sender's. `gpu_node_adopt`
    finds the same open by the pipe's dev and ino and shares its access mode, context and GEM
    handles.
- On close, `gpu_closed` removes the host fd from the table. A message awaiting receipt also
  holds the read end, so dockless polls the write end after close and cleans up the node only
  once the read end is gone. This also covers closing the socket without reading the message.
  - A dedicated thread detaches the remaining resources from the context, destroys the context,
    retires fences and drops resource references. The node's slot stays reserved until then.
    gfxstream (cf47bd2) leaves the context ID on the resource even after destroying the context.
    Without detaching first, a later unref tries to detach from the missing context and gets
    `context not found`.
- Changes to existing files are hooks of 1–2 lines each (ioctl in vm/syscall.c, mmap in
  vm/task.c, sobj_put in vm/memory.c, fd link targets in vm/procfs.c and the paths, stat and
  fstat above).
- Lock order is `proc_lock`, the mm lock, `gpu_lock`, `fence_lock`. mmap arrives holding the mm
  lock, so ioctl never reads or writes guest memory while holding `gpu_lock` (concurrent mmap
  and ioctl from Zink threads deadlocked). The renderer's fence callback takes only
  `fence_lock`.

### ioctl

dockless answers as Linux's virtio_gpu driver does. Mesa's `src/gfxstream/guest/platform/drm`
determines which calls the guest driver uses.

| ioctl | Meaning | Status |
|---|---|---|
| DRM_IOCTL_VERSION | Driver name `virtio_gpu`, major 0 | Implemented |
| DRM_IOCTL_GET_CAP | 3 for PRIME (IMPORT and EXPORT), 1 for TIMESTAMP_MONOTONIC, SYNCOBJ and SYNCOBJ_TIMELINE, otherwise EINVAL | Implemented |
| DRM_IOCTL_GEM_CLOSE | Detach the resource from the context (`stream_renderer_ctx_detach_resource`, as in Linux's `virtio_gpu_gem_object_close`) and drop the reference (`stream_renderer_resource_unref`). Defer the drop until fences for submitted work complete, as fences hold the object on Linux. gfxstream cleans up the RenderThread when the ring blob detaches | Implemented |
| VIRTGPU_GETPARAM | 1 for 3D, capset query, resource blob, host visible and context init. 0 for cross device, guest handle and the rest. The only supported capset is gfxstream-vulkan (3) | Implemented |
| VIRTGPU_GET_CAPS | Contents of capset 3 from the renderer | Implemented |
| VIRTGPU_CONTEXT_INIT | Take capset and ring count parameters and create a renderer context | Implemented |
| VIRTGPU_RESOURCE_CREATE_BLOB | Blob in host memory (`VIRTGPU_BLOB_MEM_HOST3D`). Submit any accompanying command. The guest driver's ring also uses this kind of blob | Implemented (HOST3D only) |
| VIRTGPU_RESOURCE_CREATE | Create a gfxstream ColorBuffer (2D image) or linear R8 buffer and return the GEM handle and resource ID | Implemented |
| VIRTGPU_TRANSFER_TO_HOST, VIRTGPU_TRANSFER_FROM_HOST | Transfer the range specified by box between guest memory and the host image | Implemented |
| VIRTGPU_RESOURCE_INFO | Return the renderer's resource ID (res_handle), size and blob_mem for a GEM handle | Implemented |
| VIRTGPU_MAP | Return the mmap offset (GEM handle<<32) | Implemented |
| VIRTGPU_EXECBUFFER | Send commands to the renderer. Supports ring index, FENCE_FD_IN (wait for a sync file issued here), FENCE_FD_OUT (return a sync file) and input and output syncobj arrays | Implemented |
| VIRTGPU_WAIT | Wait for all read and write fences on the BO (supports NOWAIT too) | Implemented |
| DRM_IOCTL_PRIME_HANDLE_TO_FD | Turn a GEM handle into a dma-buf fd (CLOEXEC, RDWR) | Implemented |
| DRM_IOCTL_PRIME_FD_TO_HANDLE | Import a dma-buf from the same renderer and return a GEM handle | Implemented |
| DMA_BUF_IOCTL_SYNC | Check READ, WRITE, START and END. Shared memory is coherent so no cache operations are needed | Implemented |
| DMA_BUF_IOCTL_EXPORT_SYNC_FILE, IMPORT_SYNC_FILE | Exchange dma-buf read and write fences through sync files | Implemented |
| DRM_IOCTL_SYNCOBJ_* | Binary and timeline syncobjs | Implemented (except EVENTFD) |
| Node read/poll | DRM events | Planned |

- The structs contain only u32 and u64 and have the same layout on arm64 and x86-64.

### PRIME (within one renderer)

- Each open of the node allocates GEM handles from 1 up (at most 4095). Importing the same
  resource again returns the same handle. Import attaches the resource to the context. If there
  is no context yet, CONTEXT_INIT attaches it.
- Resource IDs are global. A resource lives until all handles across all nodes, dma-buf fds,
  mmaps and pending fences are gone. Pipes track fds as for sync files and keep them alive while
  an SCM_RIGHTS message awaits receipt.
- A dma-buf mmap uses byte offsets from the start of the resource and shares the node mmap's
  sobj. Offset and address are 16 KB aligned. The link points to `/dmabuf:`. SET_NAME is
  unsupported (ENOTTY).
- All handles and fds for a resource share reader and writer fences. Each set keeps the latest
  point per timeline. EXECBUFFER registers as a writer on every BO supplied. IMPORT_SYNC_FILE
  registers a reader for READ and a writer for WRITE or RW, leaving the original fd open.
- EXPORT_SYNC_FILE returns a sync file combining pending points for writers on READ and for both
  readers and writers on WRITE or RW (CLOEXEC, at most 64 timelines). An empty set is complete.
- poll returns POLLIN once writers finish and POLLOUT once readers finish too. Each host fd
  watched by ppoll, pselect6 or epoll gets an internal socketpair on first use. Registering and
  completing fences adjusts the buffers in both directions to wake host poll and kqueue.
- CREATE_BLOB passes MAPPABLE, SHAREABLE and CROSS_DEVICE to the renderer. Unlike Linux,
  dockless accepts the CROSS_DEVICE flag gfxstream sets for sharing within one renderer even
  though GETPARAM returns 0 for CROSS_DEVICE. It assigns no UUID for another device.

### DRI3 display on Xvnc

- In DRI3Open, Xvnc passes a freshly opened render node fd. The client later passes a separate
  dma-buf in PixmapFromBuffer. When Xvnc closed its fd after sending it, the client's fstat used
  to report a FIFO and libdrm's `drmGetDevice2` failed with EINVAL before checking the PCI
  address.
- Mesa's `wsi_device_matches_drm_fd` (df1275b) compares the PCI domain, bus, device and function
  from libdrm with Vulkan's `VK_EXT_pci_bus_info`. If both give `0000:00:02.0`, gfxstream can
  share the image directly. Check that the fd arrives too, since Mesa assumes the same GPU if
  DRI3Open itself fails.
- On a mismatch, WSI copies the image into a linear R8 buffer and passes that. Xvnc's GBM (Zink)
  imports the same ID as an image. gfxstream has only a Buffer and cannot look up a ColorBuffer
  allocation. The 4 in `Failed to get allocation info for ColorBuffer:4` is the ID the importer
  supplied. It says nothing about whether image creation succeeded.
- On macOS gfxstream's capset has `alwaysBlob=0`. The guest uses RESOURCE_CREATE for both images
  and buffers. For an image the host sets up a Vulkan ColorBuffer at creation. Neither
  RESOURCE_BLOB nor CREATE_GUEST_HANDLE in GETPARAM changes this distinction.
- Start serve with `DOCKLESS_GPU_TRACE=1` and run the [contrib/gpu
  demo](../contrib/gpu/gpu-x-demo). Look for `received render node`, then `RESOURCE_CREATE` with
  `target=2` and `bind=0x2` and a `PRIME import` with the same `res`.
  `target=0 format=64 bind=0x400000` means an R8 buffer. Check for `PRIME-buffer-blit=no` and
  `Present complete` in both vkcube and glxgears and check colors and updates over VNC.

- Tested on an Apple M4 with a separate renderer process and the engine sandboxed. With VNC
  connected, direct display gives 61.7 fps for 300 frames of vkcube including startup and 62.6
  fps for glxgears. Both report `PRIME-buffer-blit=no` and VNC captures show the right colors
  and shapes. For comparison, software WSI (PutImage) gives 83.0 fps for vkcube and 211 fps for
  glxgears. Direct display follows Xvnc's screen refresh (60 Hz).

#### Present without a VNC client

- Without a VNC client TigerVNC 1.15.0 advances the screen refresh count (MSC) just once a
  second. Both `startFrameClock` and `handleTimeout` in `common/rfb/VNCServerST.cxx` specify
  1000 ms. X11 clients alone leave `desktopStarted` unset. Raising `-FrameRate` has no effect.
- In FIFO mode Mesa's `wsi_common_x11.c` (df1275b) waits for Present completion and sets the
  next target to the last MSC plus 1. Once Xvnc reaches that MSC it copies the image, signals
  the idle fence and sends IdleNotify and CompleteNotify. Reacquiring an image waits for the
  xshmfence of the image IdleNotify put back in the queue. Without VNC, 300 frames of vkcube
  take about 300 seconds, past the test's 45-second limit.
- Presenting ordinary X pixmaps one at a time on the same Xvnc gives a gap between completion
  USTs (microseconds) of about 1000 ms without VNC and about 16 ms with VNC connected over
  loopback. There are 0 pixel requests. This reproduces without a GPU.
- After Xvnc starts, `gpu-x-demo` connects over VNC in shared mode and keeps the connection open
  without requesting pixels. For comparison, omit this connection with `GPU_X_VIEWER=0` and
  close any external viewers. The [WSI patch](../contrib/gpu/wsi-x11-trace.patch) prints serial,
  MSC and UST for the first 6 frames and every 60 frames. To see the display, connect a separate
  viewer in shared mode.

## Blob mmap and the guest address space (implemented)

- Guest RAM is one shared host region (RAM_IPA, 16 GB) divided into 16 KB chunks. Mapping a blob
  replaces the contents of these chunks.
  - For every 16 KB of the blob, dockless takes a RAM chunk, removes it from the guest map
    (`vcpu_vm_unmap`), replaces the host pages with the blob's pages (mach_vm_remap, shared) and
    maps it back (`vcpu_vm_map`). The interface is in vm/vcpu.h and the HVF implementation in
    vm/vcpu_hvf.c.
  - The resulting sequence of chunks forms a MAP_SHARED object (sobj). The existing code handles
    faults, each mm's host window, fork and munmap unchanged.
  - When the last reference goes away, the new `release` field in sobj_t restores the chunks to
    ordinary memory (`blob_release`). The renderer's mapping goes away when the resource is
    freed.
- Checks
  - In a standalone test, unmapping just 16 KB of a 16 GB hv_vm_map, replacing it and mapping it
    back lets guest reads and writes reach the blob.
  - In the prototype, `DOCKLESS_GPU_TRACE=1` shows that the guest and gfxstream see each other's
    writes.
- The renderer uses mach_make_memory_entry_64 (MAP_MEM_VM_SHARE) on the pages from resource_map
  to make a right for sharing and sends it by Mach with the request number. The engine maps the
  pages shared at a free address with mach_vm_map and releases the right. This mapping supplies
  the pages for the chunks above. resource_unmap removes both processes' mappings.

## Non-blob resources (implemented)

- To pass an X11 swapchain image to another process, Mesa's gfxstream creates a ColorBuffer with
  RESOURCE_CREATE. Along with width and height it supplies the row length in bytes from Vulkan
  (rowPitch) as stride and stride × height as size. After WAIT it gets a dma-buf fd through
  PRIME. The receiver imports it with PRIME and gets the resource ID with RESOURCE_INFO
  (blob_mem is 0).
  - TigerVNC's Xvnc (1.15.0) imports the fd with gbm_bo_import and reads it with gbm_bo_map.
    With Zink (25.2.8) for GBM this goes through Vulkan. For an image with a DRM modifier, Zink
    copies to another buffer and maps that buffer. Xvnc issues no direct TRANSFER_FROM_HOST on
    the image's GEM object.
- The renderer child allocates size bytes of shared memory and attaches them as one iovec
  (`stream_renderer_resource_attach_iov`) to the resource it creates with
  `stream_renderer_resource_create`. Mach passes these pages for guest mmap as for blobs above.
  gfxstream keeps the image itself separately.
  - Handles, dma-bufs, mmaps and fences work as for blobs. At the end the renderer detaches the
    iovec and frees the resource and shared memory. Each container has room for 4095 resources
    including blobs. Shared memory excluding blobs totals at most 1 GiB after rounding each size
    up to 16 KB, including memory awaiting release.
- TRANSFER waits for the resource's read and write fences, then calls
  `stream_renderer_transfer_write_iov` for TO_HOST or `stream_renderer_transfer_read_iov` for
  FROM_HOST. gfxstream finishes the copy before returning, so the next WAIT need not wait for
  the transfer itself.
  - gfxstream (cf47bd2) copies one contiguous range including gaps between rows and ignores
    offset. For padded rows, a nonzero offset or part of an image, the renderer copies a row at
    a time through temporary storage. For partial updates it reads the host image first to
    preserve pixels outside the box. offset gives the first byte to transfer. At 0 the copy
    starts at the position corresponding to the top left of the box, as in the gfxstream guest.
  - Transfers cover 1 layer at level 0 with no multisampling and flags 0. As for non-blob
    resources on Linux, transfer stride and layer_stride must be 0. The row length comes from
    stride at creation (0 means no padding).

## Fences and syncobjs

- **Implemented.** Fences are numbered per timeline (context and ring) and requested with
  `stream_renderer_create_fence`.
  - The renderer callback advances the completed number on that timeline.
  - EXECBUFFER's FENCE_FD_OUT returns the read end of a pipe as a sync file. Completion writes 1
    byte. poll and `SYNC_IOC_FILE_INFO` (status) show completion.
  - `SYNC_IOC_MERGE` combines 2 sync files and returns a new close-on-exec fd. It keeps only the
    latest number per timeline (up to 64 timelines). Once all complete, poll reports the file
    readable and FENCE_FD_IN stops waiting. `SYNC_IOC_FILE_INFO` also reports each fence's
    status.
  - The read end's dev and ino identify the sync file. It refers to the same fence across dup,
    fork, exec (except close-on-exec) and SCM_RIGHTS within the container. `/proc/<pid>/fd/N`
    points to `anon_inode:sync_file`.
  - The write end stays open after completion. Before creating another sync file, dockless uses
    poll to find and clean up pipes whose read ends have no references left. The kernel holds
    the read end between send and receipt over SCM_RIGHTS.
  - VIRTGPU_WAIT also waits for reader and writer fences imported through PRIME.
- **Implemented.** Each open of the node gets a separate syncobj handle table
  (vm/gpu_syncobj.c). Passing a syncobj fd lets another table refer to the same object. dockless
  tracks these fds as it does sync files.
  - A binary syncobj distinguishes no fence from an empty (completed) fence. On a timeline each
    point also waits for earlier fences. QUERY returns the completed point and LAST_SUBMITTED
    the submitted point.
  - EXPORT_SYNC_FILE exports the current fence. To export a particular point, first copy it to
    another syncobj with TRANSFER.
  - EXECBUFFER waits on the CPU for input fences. After a successful submit it clears inputs
    marked RESET and attaches fences to outputs. Waits and updates use the same `fence_lock` and
    condition variable as renderer completion notifications.
  - Limits are 4096 objects overall, 4096 handles per node and 1024 entries per array. EVENTFD
    is unsupported.

## x86-64(FEX)

- **Tested.** This works unchanged in a `--platform linux/amd64` container. The ioctl structs
  have the same layout as on arm64, so FEX's syscall translation needs no additions.
- Install the x86-64 build of Mesa's gfxstream driver inside the container.
- An arm64 container still refuses an exec of an x86-64 program.

## Host components

| Component | Source | License | Size |
|---|---|---|---|
| libgfxstream_backend.dylib (renderer) | google/gfxstream cf47bd2, 3 patches in `scripts/gpu/gfxstream*.patch`, abseil and protobuf linked statically. `make gpu` | Apache-2.0 (abseil also Apache-2.0, protobuf BSD-3-Clause) | 11 MB |
| libvulkan_kosmickrisp.dylib | Mesa fda2a4b, 3 KosmicKrisp patches. `make gpu` | MIT (Mesa) | 8.6 MB |

`scripts/gpu/gfxstream-cts.patch` fixes host-side gfxstream bugs found by Vulkan CTS
(`host/vulkan/vk_decoder_global_state.cpp`).

- **ASTC and ETC2 emulation.** Like `vkCreateImage`, `vkGetDeviceImageMemoryRequirements` first
  decides whether to emulate the format. If so it queries the driver with the creation info for
  the decompressed image. Passing the original ASTC format and linear tiling to KosmicKrisp
  crashes the renderer on a Metal assertion (`minimumLinearTextureAlignmentForPixelFormat`)
  during linear layout calculation.
- **Disjoint multiplanar images.** For an image with `VK_IMAGE_CREATE_DISJOINT_BIT`,
  `vkCreateImageWithRequirementsGOOGLE` leaves the requirements at 0 without querying the whole
  image. The specification forbids `vkGetImageMemoryRequirements` without a plane here
  (KosmicKrisp dereferences a NULL plane pointer and crashes). The guest driver
  (`contrib/gpu/mesa-gfxstream-guest.patch`) skips caching this 0 and queries each plane with
  `vkGetImageMemoryRequirements2`.
- **Instances without `VkApplicationInfo`.** Even when the guest omits `VkApplicationInfo`, the
  host instance uses the API version gfxstream records (1.3 on KosmicKrisp). With the previous
  default of 1.0, KosmicKrisp withheld 1.1 functions such as `vkGetPhysicalDeviceProperties2`,
  but gfxstream called them as for 1.3 and hit a NULL function pointer.

## What the container needs

dockless supplies `/dev/dri/renderD128`. The guest driver (`libvulkan_gfxstream.so`) goes in
the image. [contrib/gpu](../contrib/gpu/) has an arm64 Dockerfile, patches and instructions.

- **Vulkan.** On Ubuntu 24.04 select gfxstream from `mesa-vulkan-drivers` (vulkaninfo and vkcube
  tested with 25.2.8 on arm64 and x86-64 under FEX).
- **OpenGL.** Zink needs a recent gfxstream that passes through robustness2's `nullDescriptor`
  to start. The example uses the Mesa df1275b guest driver. `mesa-gfxstream-guest.patch` exposes
  DRM and PCI information for device matching and handles opaque fds the same way as dma-bufs.
  When the row pitch is unavailable it supplies a linear layout, rounding the pitch up to a
  multiple of 256 bytes if needed.
- **Zink, GLX, EGL and GBM in Mesa 25.2.8.** Apply the patches in this order.
  - `zink-line-emulation-location.patch` matches Location across shaders. A mismatch breaks line
    stipple patterns.
  - `zink-wide-lines.patch` expands lines into quads. KosmicKrisp lacks `wideLines`, so even
    wide lines would otherwise be 1 pixel wide.
  - `zink-gfxstream-linear-import.patch` lets Zink import as linear the images it rejects
    because Xvnc supplies no modifier. Set `ZINK_GFXSTREAM_LINEAR_IMPORT=1` only for Xvnc and
    only when the layout is known.
- **Direct display on X11.** Start TigerVNC 1.14 or later with DRI3 and GBM enabled (the 1.15.0
  deb in the example) using `-rendernode /dev/dri/renderD128` and pass image fds over a unix
  socket. On 1.15.0 Present runs at 1 Hz without a VNC connection, so the demo keeps one open
  without requesting pixels. MIT-SHM is optional for the software WSI used for comparison and
  untested on dockless. Direct display does not need it.

The example image and demo select drivers with these environment variables.

| Environment variable | Purpose |
|---|---|
| `VK_DRIVER_FILES=/opt/guest/icd.json` | Use the new gfxstream for Vulkan. |
| `LD_LIBRARY_PATH=/opt/mesa/lib` | Prefer the shared libraries from the Mesa build. |
| `LIBGL_DRIVERS_PATH=/opt/mesa/lib/dri` | Set the DRI driver search path (Xvnc alone also looks for the distribution's swrast first). |
| `GBM_BACKENDS_PATH=/opt/mesa/lib/gbm` | Use Mesa's dri_gbm for GBM. |
| `__GLX_VENDOR_LIBRARY_NAME=mesa` | Have GLVND select Mesa's GLX. |
| `__EGL_VENDOR_LIBRARY_FILENAMES=/opt/mesa/share/glvnd/egl_vendor.d/50_mesa.json` | Have GLVND select Mesa's EGL. |
| `MESA_LOADER_DRIVER_OVERRIDE=zink` | Use Zink for GLX and GBM. |
| `LIBGL_KOPPER_DRI2=true` | Allow Kopper's Vulkan WSI even on Xvnc with DRI3 1.0. |

## The renderer process (implemented)

- Each engine for a container requesting a GPU starts one child. Before entering the sandbox,
  `gpu_prepare` in `run.c` starts the same executable as `dockless __gpu <dir> <name>`. The
  child gets only one end of a socketpair (fd 3) and stderr. It loads gfxstream and KosmicKrisp
  without using Hypervisor.framework. It handles guest commands outside the engine's sandbox.
  Test with trusted images.
- The parent registers a one-time name with bootstrap_check_in. The child finds it with
  bootstrap_look_up and passes a reply port. Both check the sender PID of Mach messages and
  release the registration port once they exchange the dedicated blob port. From then on the
  engine uses only established channels. The only addition to Seatbelt allows signals to
  children (`(allow signal (target children))`) so the engine can kill a hung child with
  SIGKILL.
- The socket carries an operation, sequence number and arguments (names and commands follow as
  bytes). The reply carries the same number, the result and any capset contents needed. Only one
  request is outstanding at a time. Number 0 marks asynchronous fence completions, which the
  engine's reader thread handles even while waiting for a reply. The monitor reports container
  startup only after the renderer initializes.
- **Disconnects and timeouts.** If a reply takes more than 10 seconds from send (30 seconds for
  context_destroy) or the connection breaks, the engine logs one error, terminates the child and
  reaps it. A dedicated thread in the child also watches for disconnects and kills the child
  with SIGKILL if the engine exits first. Pending and subsequent GPU ioctls and new GPU mmaps
  return EIO. All outstanding fences count as complete, sync files become readable and syncobj
  waiters wake up. Pages already in the guest remain readable and writable until resource
  release. The container keeps running. The renderer does not restart.
- `scripts/gpu/gfxstream-fault-signals.patch` leaves synchronous exception signals (SIGSEGV,
  SIGBUS, SIGILL) unblocked even in gfxstream's Thread::maskAllSignals. gfxstream blocks all
  signals when creating a RenderThread. On macOS a faulting thread with signals blocked repeats
  the same instruction instead of dying. With the patch the child crashes and the engine detects
  a disconnect. Hangs go undetected while no reply is due.

## Test results

Measurements use Xvfb and `MESA_VK_WSI_DEBUG=sw,noshm` in an ubuntu:24.04 container on an Apple
M4.

| | arm64 | x86-64(FEX) |
|---|---|---|
| `vulkaninfo` | `Virtio-GPU GFXStream (Apple M4)`, Vulkan 1.3.368 | Same (driverName `gfxstream (KosmicKrisp)`) |
| `glxinfo -B`(Zink) | OpenGL 4.6 core | OpenGL 4.6 core |
| `vkcube --c 300` | About 280 fps including startup | About 220 fps |
| `glxgears` (Zink, 300x300) | About 380 fps | About 390 fps |
| `glxgears` (Zink, 1600x1000) | 2.6–3.1 fps on a busy host (llvmpipe 10–14 fps) | Unmeasured |

- Large windows are slow because the display path reads back GPU memory, copies it on the CPU
  and sends it over the X11 socket. Rendering itself is fast.
- **Vulkan CTS** (deqp-vk from VK-GL-CTS vulkan-cts-1.4.7.2) compares 54,254 cases on dockless
  and on KosmicKrisp directly on the Mac. The renderer runs in a separate process and the guest
  driver is Mesa df1275b (`contrib/gpu/mesa-gfxstream-guest.patch`).
  - The selection covers all of memory and all of api except copy_and_blit and image_clearing
    (too large) and external (no PRIME). For synchronization and synchronization2 it covers the
    basics including basic, smoke, implicit and timeline_semaphore (excluding external
    semaphores such as cross_instance), plus 1/4 of synchronization2.op. It covers 1/2 of
    compute.pipeline.

    | | Pass | NotSupported | QualityWarning | Fail | Crash |
    |---|---|---|---|---|---|
    | Mac directly | 26,969 | 27,281 | 4 | 0 | 0 |
    | dockless | 26,372 | 27,839 | 43 | 0 | 0 |

  - The 1,525 cases that pass directly on the Mac but give NotSupported on dockless need
    extensions gfxstream omits (1,428 for `workgroup_memory_explicit_layout`, the rest for Metal
    WSI and buffer_marker). Conversely, 967 cases run only on gfxstream.
  - The 39 extra QualityWarning results are "Allocation callbacks not called" in
    `api.object_management.alloc_callback_fail`. The guest driver skips the application's
    allocation callbacks.
  - The run takes about 15 minutes directly on the Mac and about 1½ hours on dockless. Some
    cases take about 10 seconds each on dockless (multiplanar format queries, for example, about
    1 second on the Mac).
  - See [scripts/gpu/cts](../scripts/gpu/cts/README.md) for instructions. `build.sh` builds the
    container image, deqp-vk for arm64 and the Mac and the case list. `cts-mac.sh` and
    `cts-dkl.sh` run the tests and `compare.sh` compares results. `cts-run.sh` records a crashed
    case as Crash and continues with the rest. `cts-dkl.sh` recreates the container if the
    renderer crashes or deqp-vk exits abnormally. On dockless, deqp-vk restarts every 500 cases
    (see "The guest driver leaves the node open" below).
- **Tests specific to dockless** (`.build/gpu-test/stress`). All 7 pass, covering 200
  computations on 1M elements, 8 threads × 100 iterations, fork, creating and freeing 200 blobs
  (a leak would exceed the limit of 4096), large allocations up to 256 MiB and 2 concurrent
  processes.
- The GPU work found 3 general bugs unrelated to the GPU, fixed in 0.3.3: slow sched_yield on
  macOS, write prefaulting and futex deadline overflow.

## Trying it

```sh
make && make gpu
# Start with a separate home and socket from the launchd server
DOCKLESS_HOME="$PWD/.build/gpu-test/home" \
  bin/dockless serve --socket /tmp/dkl-gpu-d5.sock

# In another terminal, select the gfxstream that ships with arm64 Ubuntu
export DOCKER_HOST=unix:///tmp/dkl-gpu-d5.sock
docker run --rm ubuntu:24.04 sh -c 'test ! -e /dev/dri'
docker run --rm --device /dev/dri ubuntu:24.04 sh -c 'test -c /dev/dri/renderD128'
docker run --rm --gpus all ubuntu:24.04 sh -ec '
  apt-get update
  DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends vulkan-tools mesa-vulkan-drivers libvulkan1
  test -c /dev/dri/renderD128
  VK_DRIVER_FILES=/usr/share/vulkan/icd.d/gfxstream_vk_icd.json vulkaninfo --summary'
# OpenGL: Xvfb :1 & DISPLAY=:1 MESA_LOADER_DRIVER_OVERRIDE=zink LIBGL_KOPPER_DRI2=1 MESA_VK_WSI_DEBUG=sw,noshm glxinfo -B
```

- Two things to watch for with Xvfb
  - Without DRI3, Zink needs `LIBGL_KOPPER_DRI2=1`.
  - Without a CRTC, Present gets a simulated vblank once a second.
- dockless build makes only arm64 images. For x86-64, install and test inside a
  `--platform linux/amd64` container.
- Put the FEX that matches this dockless at `bin/dkl-amd64`.

## Open issues

- **Display over VNC (no Mac window).** A window would take focus, so Xvnc in the container owns
  the screen and the user connects a VNC viewer to the port published with `-p`.
  - The GPU renders through Zink and gfxstream. In the DRI3 test above, PRIME passes the image
    and Xvnc copies it to the screen. With the software WSI used for comparison the client sends
    pixels over X11. Neither path needs KMS or an API to pass IOSurfaces.
  - Copy speed remains an issue. With `MESA_VK_WSI_DEBUG=sw,noshm` each frame goes over the X11
    socket, giving about 3 fps at 1600x1000. Work remains to get MIT-SHM (SysV shared memory)
    running (the hang with shm is still uninvestigated) and reduce copying and prefault costs.
    Estimate several days to 1 week.
- **Suspend.** dockless has no container checkpoints yet (docker pause works because the
  renderer keeps its state). Keep GPU state restorable.
  - Start the renderer with `ANDROID_GFXSTREAM_CAPTURE_VK_SNAPSHOT=1` and use
    `stream_renderer_snapshot` and `restore`.
  - dockless keeps the resource table (res, ctx and chunks holding blobs) and timeline fence
    values. On restore, have the renderer export the blobs again and put them back in the same
    chunks.
  - [`gfxstream.patch`](../scripts/gpu/gfxstream.patch) saves and restores timeline semaphore
    values. It also reuses one fence per device for semaphore exports to avoid exhausting
    `MTLSharedEvent` objects.
- **Stippled lines.** KosmicKrisp lacks Vulkan line stippling (`stippledBresenhamLines` and the
  like). Zink (25.2.8) emulates it with geometry and fragment shaders (`no_linestipple` in
  `zink_screen.c`, `lower_line_stipple_gs` and `_fs` in `zink_compiler.c`).
  - The geometry shader outputs the position along the line as `__stipple`. The fragment shader
    reads it with `interpolateAtSample` and discards pixels with the sample mask.
  - **A Zink bug breaks this emulation.** The two `__stipple` variables get different SPIR-V
    Locations (1 in the geometry shader, 0 in the fragment shader, confirmed with
    `ZINK_DEBUG=spirv`).
    After `zink_compiler_assign_io` matches the shaders' inputs and outputs, the two shaders
    take their numbers from `num_outputs++` and `num_inputs++` respectively
    (`zink_compiler.c:641`, `679`).
  - When linking shaders, KosmicKrisp removes both as an unmatched output and input
    (`remove_dead_varyings` in `nir_opt_varyings`). The specification allows this. The undefined
    value the fragment shader reads becomes 0, so only the low bit of the pattern matters (0F0F
    gives a solid line, F0F0, AAAA and 0000 draw nothing). The output and input are both absent
    from the Metal shaders KosmicKrisp emits (`MESA_KK_DEBUG=msl`).
  - **A Zink patch fixes this in tests.** In `zink_compiler_assign_io`, set `num_outputs` and
    `num_inputs` for the geometry and fragment shader pair to the number after the linked
    outputs (`io.reserved`). Use the same count for smooth line emulation (`__line_coord`). The
    patch touches only `zink_compiler.c`, about 20 lines.
    With `LD_LIBRARY_PATH` selecting the patched Mesa 25.2.8 (Zink only, about 4 minutes to
    build in an arm64 container), 0F0F, F0F0, AAAA, 00FF and 0000 all render as in llvmpipe.
  - Zink comes from the container's Mesa (Ubuntu's), so production use needs a patched Mesa in
    the container or an upstream fix.
- **Wide lines.** KosmicKrisp reports `wideLines` as false (Metal lacks it). Zink (25.2.8) has
  no wide line emulation and reports a width range of 1..1. `glLineWidth` gives 1 pixel without
  a GL error.
  - **A Zink patch emulates wide lines in tests** (on top of the stipple patch, about 170 lines
    in 7 Zink files).
    - On devices with geometry shaders but no `wideLines`, set `no_widelines` and report a width
      range of 1..255.
    - For widths over 1 the geometry shader expands the line into a quad (triangle strip). As
      for aliased GL lines, lines longer along x expand vertically and those longer along y
      expand horizontally. This shares the smooth line emulation code and passes width through
      the same push constant.
    - For a stippled wide line, copy the stipple position (`__stipple`) to the quad's vertices
      too. The fragment shader's stipple test works unchanged.
  - All 4 test lines match llvmpipe pixel for pixel (stippled, 5 pixels wide, stippled and 3
    pixels wide, steep and 3 pixels wide). glxgears and GL 4.6 still work.
  - Both patches are in [contrib/gpu](../contrib/gpu/) (`zink-line-emulation-location.patch` and
    `zink-wide-lines.patch`). Neither has gone upstream yet.
- Both patches apply to the container's Mesa (Zink). Production use needs a patched Mesa in the
  container or an upstream fix.
- **The guest driver leaves the node open.** Each pair of vkCreateInstance and vkDestroyInstance
  calls adds one node fd (Mesa df1275b's gfxstream guest driver). Open nodes keep their
  contexts, so gfxstream's RenderThread count keeps growing too ("High number of active render
  threads").
  - dockless can open 1024 nodes (`MAXGPUFD`). Repeatedly creating and destroying an instance
    and device makes `vkEnumeratePhysicalDevices` return `VK_ERROR_INITIALIZATION_FAILED` on
    iteration 1,020. When deqp-vk creates over a thousand instances in one process, SIGKILL ends
    it (sender unknown). CTS avoids this by restarting deqp-vk every 500 cases.
  - The leak is in the guest driver. A long-running process eventually hits even a higher limit.
- **ASTC is always emulated.** KosmicKrisp does not expose linear ASTC, so gfxstream always
  decompresses ASTC to emulate it even though the Apple GPU supports it (`needEmulatedAstc`).
- gfxstream crashed once at exit (`BoxedHandleManager::eraseReverseMappingLocked`, when vkcube
  aborted).
- poll on the node.
