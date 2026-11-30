# prime-scanout

A Vulkan layer that lets the compositor's GPU show a game rendered on another
GPU directly (direct scanout), instead of compositing every frame.

## The problem

On a hybrid system, say a discrete NVIDIA GPU rendering a game and an AMD
integrated GPU driving the monitor, a fullscreen game can never be scanned out
directly on Wayland. The game's buffers are allocated by the GPU that renders
them, and a display GPU won't make a framebuffer of memory another GPU
allocated: amdgpu refuses it outright ("Cannot create framebuffer from
imported dma_buf"). So the compositor composites every single frame, at the
cost of GPU time on the integrated GPU and a frame of latency.

## What the layer does

On Wayland, for a game rendering on a different GPU than the compositor's, the
layer owns the swapchain:

1. The game renders into images in its own GPU's memory, at full speed.
2. Each present copies the image into a linear buffer **the compositor's GPU
   allocated** (with gbm, imported into the rendering GPU as a dma-buf). That
   one copy over PCIe already happens without the layer, when the driver hands
   frames to the compositor.
3. The copy's completion goes to the compositor as the buffer's fence, so
   nothing waits on the CPU.
4. The compositor's GPU can scan that buffer out: it allocated it.

In a window the buffer is composited as usual. Fullscreen, the compositor can
show it directly.

HDR works too: HDR10 swapchains get a PQ / BT.2020 image description with the
game's HDR metadata (colour-management protocol), scRGB ones the scRGB
description, and pass-through ones are left to the game's own colour
management (mpv).

The layer stays out of the way when it can't help: X11 surfaces, a game
rendering on the compositor's own GPU, a compositor without what it needs, or
a format or colour space it doesn't handle. Those swapchains go to the driver
as before.

## Requirements

- Wayland compositor with linux-dmabuf v4 feedback (to find its GPU) and
  direct scanout of fullscreen client buffers. It should honour the buffer's
  implicit fence.
- For HDR: the colour-management protocol (`wp_color_manager_v1`) with
  parametric descriptions (PQ, BT.2020).
- Vulkan driver on the rendering GPU with `VK_EXT_external_memory_dma_buf`,
  `VK_EXT_image_drm_format_modifier`, `VK_EXT_queue_family_foreign`,
  `VK_KHR_external_semaphore_fd` (sync_fd export) and
  `VK_EXT_physical_device_drm`.
- gbm on the compositor's GPU (Mesa).

## Compatibility

**Verified:** Cinnamon's Muffin on Wayland, AMD integrated GPU (amdgpu)
driving the monitor, NVIDIA RTX 5070 (proprietary driver) rendering. vkcube,
mpv (HDR10), and World of Warcraft through Proton with DXVK (HDR10, with and
without lsfg-vk frame generation) are scanned out directly.

**Expected to work, untested:** other compositors with the requirements above
(Mutter, KWin, wlroots-based, smithay-based). Without colour management, HDR
swapchains are left to the driver.

**Untested:** other GPU pairs (AMD + AMD, Intel + NVIDIA, NVIDIA driving the
monitor). On some, the display GPU may already accept the other GPU's buffers,
and then the layer saves nothing.

## Building and installing

```sh
meson setup build
meson compile -C build
sudo meson install -C build
```

This installs `libVkLayer_prime_scanout.so` and an explicit layer manifest in
`share/vulkan/explicit_layer.d`. An Arch `PKGBUILD` is in `packaging/`.

## Using it

The layer is off unless enabled:

```sh
VK_INSTANCE_LAYERS=VK_LAYER_prime_scanout %command%
```

(the Steam launch option form; drop `%command%` elsewhere).

It is an **explicit** layer on purpose. The Vulkan loader places explicit
layers enabled this way below every implicit layer, so layers that present
frames of their own, like lsfg-vk's frame generation, present through it. As
an implicit layer it could land above them and take the swapchain first.

Environment variables:

| Variable | Effect |
|---|---|
| `PRIME_SCANOUT_DEBUG=1` | Log what the layer does to stderr, including presents per second every 5 s |
| `PRIME_SCANOUT_TEARING=1` | Ask the compositor to tear for immediate-mode swapchains (`tearing-control-v1`). Off by default: a compositor that holds such buffers until the vertical blank only caps the game at the refresh rate |

With Proton, `PROTON_LOG=1` puts the layer's messages in `~/steam-<appid>.log`.
A working setup logs, for example:

```
prime-scanout: taking over a 1920x1080 swapchain (3 images, XB30, colour space 1000104008, present mode 0): copies into the compositor GPU's buffers
prime-scanout: first present (copy handed over with a fence)
```

## Limitations

- Wayland surfaces only; games running through Xwayland aren't affected.
- One copy per frame remains (rendering GPU to the compositor GPU's buffer).
  That is the minimum while one GPU renders and another displays.
- Extensions taking a swapchain handle that the layer doesn't implement are
  hidden from the game: `VK_KHR_present_wait(2)`, `VK_KHR_present_id(2)`,
  `VK_EXT/KHR_swapchain_maintenance1`, `VK_NV_low_latency2` (Reflex),
  `VK_GOOGLE_display_timing`, `VK_EXT_present_timing`.
- Presentation follows the swapchain's present mode with frame callbacks
  (FIFO) or without waiting (mailbox, immediate); no presentation-time
  feedback yet.

## The proper fix

This belongs in the rendering GPU's driver: when the compositor's dma-buf
feedback says scanout-capable buffers live on another device, the driver's
swapchain could allocate there. The layer shows that it works.

## License

MIT, see [LICENSE](LICENSE).
