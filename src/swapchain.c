/*
 * The layer's swapchains.
 *
 * The game gets images in its own GPU's memory. Each present copies the image
 * into a linear buffer allocated with gbm on the compositor's GPU (imported
 * into the game's GPU as a dma-buf), hands the copy's sync_file to that
 * buffer as its write fence, and attaches the buffer to the game's
 * wl_surface. The compositor's GPU can scan that buffer out: it allocated it.
 *
 * Wayland traffic goes through the game's wl_display on the layer's own event
 * queue, as Mesa's WSI does.
 */
#define _GNU_SOURCE
#include <drm_fourcc.h>
#include <errno.h>
#include <inttypes.h>
#include <fcntl.h>
#include <gbm.h>
#include <linux/dma-buf.h>
#include <poll.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <time.h>
#include <unistd.h>
#include <wayland-client.h>
#include <xf86drm.h>

#include "prime-scanout.h"
#include "linux-dmabuf-v1-client-protocol.h"
#include "color-management-v1-client-protocol.h"
#include "tearing-control-v1-client-protocol.h"

#define N_SCANOUT_BUFFERS 4
#define MAX_SWAPCHAINS 16
#define FRAME_WAIT_TIMEOUT_MS 100
#define BUFFER_WAIT_TIMEOUT_MS 1000
#define MAX_COLOR_SURFACES 16

/* One per wl_display the game uses: the layer's view of the compositor */
struct ps_display {
  struct wl_display *display;
  struct wl_event_queue *queue;
  struct wl_display *wrapper;
  struct wl_registry *registry;
  struct zwp_linux_dmabuf_v1 *dmabuf;
  dev_t main_device;
  bool have_main_device;
  bool feedback_done;
  int drm_fd;
  struct gbm_device *gbm;
  pthread_mutex_t lock;

  /* Colour management: what the compositor supports */
  struct wp_color_manager_v1 *color_manager;
  bool cm_parametric, cm_mastering, cm_scrgb, cm_tf_pq, cm_primaries_bt2020;
  /* Only one colour management surface per wl_surface is allowed: kept
   * across the swapchains of a surface */
  struct {
    struct wl_surface *wl_surface;
    struct wp_color_management_surface_v1 *cm_surface;
    bool has_description;
  } color_surfaces[MAX_COLOR_SURFACES];

  /* Tearing control, also one per wl_surface */
  struct wp_tearing_control_manager_v1 *tearing_manager;
  struct {
    struct wl_surface *wl_surface;
    struct wp_tearing_control_v1 *control;
  } tearing_surfaces[MAX_COLOR_SURFACES];
};

struct app_image {
  VkImage image;
  VkDeviceMemory memory;
  bool acquired;
};

struct scanout_buffer {
  struct gbm_bo *bo;
  int fd;
  uint32_t stride;
  VkImage image;
  VkDeviceMemory memory;
  struct wl_buffer *wl_buffer;
  bool busy;
  VkCommandBuffer cmd;
  VkFence fence;
  bool fence_pending;
  VkSemaphore semaphore;
};

struct ps_swapchain {
  struct ps_device *dev;
  struct ps_display *display;
  struct wl_surface *surface;
  pthread_mutex_t lock;

  VkExtent2D extent;
  VkFormat format;
  VkFormat scanout_format;
  uint32_t drm_format;
  VkPresentModeKHR present_mode;

  uint32_t n_images;
  struct app_image *images;
  uint32_t next_image;

  struct scanout_buffer buffers[N_SCANOUT_BUFFERS];
  VkCommandPool pool;

  struct wl_callback *frame_callback;

  /* HDR: the image description to set before the next commit */
  VkColorSpaceKHR color_space;
  struct wl_surface *app_surface;
  VkHdrMetadataEXT hdr_metadata;
  bool have_hdr_metadata;
  bool description_dirty;
  bool tearing_dirty;

  bool logged_first_present;
  uint64_t presents;
  uint64_t dropped;
  /* Debug: presents per second over 5 s windows */
  double stats_start;
  uint64_t stats_presents, stats_dropped;
};

static pthread_mutex_t table_lock = PTHREAD_MUTEX_INITIALIZER;
static struct ps_swapchain *swapchains[MAX_SWAPCHAINS];
static struct ps_display *displays[MAX_SWAPCHAINS];

bool
ps_is_own_swapchain (VkSwapchainKHR handle)
{
  bool own = false;

  if (!handle)
    return false;
  pthread_mutex_lock (&table_lock);
  for (int i = 0; i < MAX_SWAPCHAINS; i++)
    if (swapchains[i] && (VkSwapchainKHR) (uintptr_t) swapchains[i] == handle)
      own = true;
  pthread_mutex_unlock (&table_lock);
  return own;
}

static struct ps_swapchain *
from_handle (VkSwapchainKHR handle)
{
  return (struct ps_swapchain *) (uintptr_t) handle;
}

/* Wayland */

static double
now_ms (void)
{
  struct timespec ts;

  clock_gettime (CLOCK_MONOTONIC, &ts);
  return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6;
}

/* Dispatches the layer's queue, waiting at most @timeout_ms for events.
 * libwayland's own timeout dispatch copes with the game's threads reading
 * the same connection (their reads fill the layer's queue too). Returns the
 * number of events dispatched, 0 on timeout, -1 on error. */
static int
dispatch_timeout (struct ps_display *d, int timeout_ms)
{
  struct timespec timeout = {
    .tv_sec = timeout_ms / 1000, .tv_nsec = (long) (timeout_ms % 1000) * 1000000 };

  wl_display_flush (d->display);
  return wl_display_dispatch_queue_timeout (d->display, d->queue, &timeout);
}

static void
feedback_done (void *data, struct zwp_linux_dmabuf_feedback_v1 *fb)
{
  ((struct ps_display *) data)->feedback_done = true;
}

static void
feedback_format_table (void *data, struct zwp_linux_dmabuf_feedback_v1 *fb,
                       int32_t fd, uint32_t size)
{
  close (fd);
}

static void
feedback_main_device (void *data, struct zwp_linux_dmabuf_feedback_v1 *fb,
                      struct wl_array *device)
{
  struct ps_display *d = data;

  if (device->size == sizeof (dev_t))
    {
      memcpy (&d->main_device, device->data, sizeof (dev_t));
      d->have_main_device = true;
    }
}

static void feedback_tranche_done (void *data, struct zwp_linux_dmabuf_feedback_v1 *fb) {}
static void feedback_tranche_target_device (void *data, struct zwp_linux_dmabuf_feedback_v1 *fb,
                                            struct wl_array *device) {}
static void feedback_tranche_formats (void *data, struct zwp_linux_dmabuf_feedback_v1 *fb,
                                      struct wl_array *indices) {}
static void feedback_tranche_flags (void *data, struct zwp_linux_dmabuf_feedback_v1 *fb,
                                    uint32_t flags) {}

static const struct zwp_linux_dmabuf_feedback_v1_listener feedback_listener = {
  feedback_done, feedback_format_table, feedback_main_device, feedback_tranche_done,
  feedback_tranche_target_device, feedback_tranche_formats, feedback_tranche_flags,
};

static void cm_supported_intent (void *data, struct wp_color_manager_v1 *cm, uint32_t intent) {}

static void
cm_supported_feature (void *data, struct wp_color_manager_v1 *cm, uint32_t feature)
{
  struct ps_display *d = data;

  if (feature == WP_COLOR_MANAGER_V1_FEATURE_PARAMETRIC)
    d->cm_parametric = true;
  else if (feature == WP_COLOR_MANAGER_V1_FEATURE_SET_MASTERING_DISPLAY_PRIMARIES)
    d->cm_mastering = true;
  else if (feature == WP_COLOR_MANAGER_V1_FEATURE_WINDOWS_SCRGB)
    d->cm_scrgb = true;
}

static void
cm_supported_tf_named (void *data, struct wp_color_manager_v1 *cm, uint32_t tf)
{
  if (tf == WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_ST2084_PQ)
    ((struct ps_display *) data)->cm_tf_pq = true;
}

static void
cm_supported_primaries_named (void *data, struct wp_color_manager_v1 *cm, uint32_t primaries)
{
  if (primaries == WP_COLOR_MANAGER_V1_PRIMARIES_BT2020)
    ((struct ps_display *) data)->cm_primaries_bt2020 = true;
}

static void cm_done (void *data, struct wp_color_manager_v1 *cm) {}

static const struct wp_color_manager_v1_listener color_manager_listener = {
  cm_supported_intent, cm_supported_feature, cm_supported_tf_named,
  cm_supported_primaries_named, cm_done,
};

static void
registry_global (void *data, struct wl_registry *registry, uint32_t name,
                 const char *interface, uint32_t version)
{
  struct ps_display *d = data;

  if (!strcmp (interface, zwp_linux_dmabuf_v1_interface.name) && version >= 4)
    d->dmabuf = wl_registry_bind (registry, name, &zwp_linux_dmabuf_v1_interface, 4);
  else if (!strcmp (interface, wp_tearing_control_manager_v1_interface.name))
    d->tearing_manager = wl_registry_bind (registry, name,
                                           &wp_tearing_control_manager_v1_interface, 1);
  else if (!strcmp (interface, wp_color_manager_v1_interface.name))
    {
      d->color_manager = wl_registry_bind (registry, name, &wp_color_manager_v1_interface, 1);
      wp_color_manager_v1_add_listener (d->color_manager, &color_manager_listener, d);
    }
}

static void registry_global_remove (void *data, struct wl_registry *registry, uint32_t name) {}

static const struct wl_registry_listener registry_listener = {
  registry_global, registry_global_remove,
};

static int
open_render_node (dev_t device)
{
  drmDevicePtr drm_device;
  int fd = -1;

  if (drmGetDeviceFromDevId (device, 0, &drm_device) != 0)
    return -1;
  if (drm_device->available_nodes & (1 << DRM_NODE_RENDER))
    fd = open (drm_device->nodes[DRM_NODE_RENDER], O_RDWR | O_CLOEXEC);
  drmFreeDevice (&drm_device);
  return fd;
}

/* The compositor's GPU for @wl_display, opened once per display */
static struct ps_display *
get_display (struct wl_display *wl_display)
{
  struct ps_display *d = NULL;

  pthread_mutex_lock (&table_lock);
  for (int i = 0; i < MAX_SWAPCHAINS; i++)
    if (displays[i] && displays[i]->display == wl_display)
      d = displays[i];
  pthread_mutex_unlock (&table_lock);
  if (d)
    return d->gbm ? d : NULL;

  d = calloc (1, sizeof *d);
  d->display = wl_display;
  d->drm_fd = -1;
  pthread_mutex_init (&d->lock, NULL);
  d->queue = wl_display_create_queue (wl_display);
  d->wrapper = wl_proxy_create_wrapper (wl_display);
  wl_proxy_set_queue ((struct wl_proxy *) d->wrapper, d->queue);
  d->registry = wl_display_get_registry (d->wrapper);
  wl_registry_add_listener (d->registry, &registry_listener, d);
  wl_display_roundtrip_queue (wl_display, d->queue);
  wl_display_roundtrip_queue (wl_display, d->queue);

  if (d->dmabuf)
    {
      struct zwp_linux_dmabuf_feedback_v1 *fb =
        zwp_linux_dmabuf_v1_get_default_feedback (d->dmabuf);
      zwp_linux_dmabuf_feedback_v1_add_listener (fb, &feedback_listener, d);
      while (!d->feedback_done &&
             wl_display_dispatch_queue (wl_display, d->queue) >= 0)
        ;
      zwp_linux_dmabuf_feedback_v1_destroy (fb);
    }

  if (d->have_main_device)
    {
      d->drm_fd = open_render_node (d->main_device);
      if (d->drm_fd >= 0)
        d->gbm = gbm_create_device (d->drm_fd);
    }

  if (d->gbm)
    ps_dbg ("compositor GPU %u:%u, gbm backend %s", major (d->main_device),
            minor (d->main_device), gbm_device_get_backend_name (d->gbm));
  else
    ps_log ("no compositor GPU found (linux-dmabuf v4 main device), not taking over swapchains");

  pthread_mutex_lock (&table_lock);
  for (int i = 0; i < MAX_SWAPCHAINS; i++)
    if (!displays[i])
      {
        displays[i] = d;
        break;
      }
  pthread_mutex_unlock (&table_lock);
  return d->gbm ? d : NULL;
}

static bool
same_device (struct ps_device *dev, dev_t device)
{
  return (dev->primary_dev && dev->primary_dev == device) ||
         (dev->render_dev && dev->render_dev == device);
}

/* Formats: the scanout buffer has the swapchain format's UNORM bytes */
static bool
map_format (VkFormat format, VkCompositeAlphaFlagBitsKHR alpha,
            VkFormat *scanout_format, uint32_t *drm_format)
{
  bool opaque = alpha == VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;

  switch (format)
    {
    case VK_FORMAT_B8G8R8A8_UNORM:
    case VK_FORMAT_B8G8R8A8_SRGB:
      *scanout_format = VK_FORMAT_B8G8R8A8_UNORM;
      *drm_format = opaque ? DRM_FORMAT_XRGB8888 : DRM_FORMAT_ARGB8888;
      return true;
    case VK_FORMAT_R8G8B8A8_UNORM:
    case VK_FORMAT_R8G8B8A8_SRGB:
      *scanout_format = VK_FORMAT_R8G8B8A8_UNORM;
      *drm_format = opaque ? DRM_FORMAT_XBGR8888 : DRM_FORMAT_ABGR8888;
      return true;
    case VK_FORMAT_A2R10G10B10_UNORM_PACK32:
      *scanout_format = format;
      *drm_format = opaque ? DRM_FORMAT_XRGB2101010 : DRM_FORMAT_ARGB2101010;
      return true;
    case VK_FORMAT_A2B10G10R10_UNORM_PACK32:
      *scanout_format = format;
      *drm_format = opaque ? DRM_FORMAT_XBGR2101010 : DRM_FORMAT_ABGR2101010;
      return true;
    case VK_FORMAT_R16G16B16A16_SFLOAT:
      *scanout_format = format;
      *drm_format = opaque ? DRM_FORMAT_XBGR16161616F : DRM_FORMAT_ABGR16161616F;
      return true;
    default:
      return false;
    }
}

static int
find_memory_type (struct ps_device *dev, uint32_t bits, VkMemoryPropertyFlags want)
{
  for (uint32_t i = 0; i < dev->memory_props.memoryTypeCount; i++)
    if ((bits & (1u << i)) &&
        (dev->memory_props.memoryTypes[i].propertyFlags & want) == want)
      return i;
  for (uint32_t i = 0; i < dev->memory_props.memoryTypeCount; i++)
    if (bits & (1u << i))
      return i;
  return -1;
}

static void
buffer_release (void *data, struct wl_buffer *wl_buffer)
{
  ((struct scanout_buffer *) data)->busy = false;
}

static const struct wl_buffer_listener buffer_listener = { buffer_release };

static void
frame_done (void *data, struct wl_callback *callback, uint32_t time)
{
  struct ps_swapchain *sc = data;

  if (sc->frame_callback == callback)
    sc->frame_callback = NULL;
  wl_callback_destroy (callback);
}

static const struct wl_callback_listener frame_listener = { frame_done };

static bool
create_scanout_buffer (struct ps_swapchain *sc, struct scanout_buffer *buf)
{
  struct ps_device *dev = sc->dev;
  VkDevice device = dev->device;

  buf->fd = -1;
  buf->bo = gbm_bo_create (sc->display->gbm, sc->extent.width, sc->extent.height,
                           sc->drm_format,
                           GBM_BO_USE_SCANOUT | GBM_BO_USE_LINEAR | GBM_BO_USE_RENDERING);
  if (!buf->bo)
    {
      ps_log ("gbm_bo_create %ux%u %.4s failed: %s", sc->extent.width, sc->extent.height,
              (char *) &sc->drm_format, strerror (errno));
      return false;
    }
  buf->fd = gbm_bo_get_fd (buf->bo);
  buf->stride = gbm_bo_get_stride (buf->bo);

  VkSubresourceLayout plane = { .offset = 0, .rowPitch = buf->stride };
  VkImageDrmFormatModifierExplicitCreateInfoEXT modifier = {
    VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_EXPLICIT_CREATE_INFO_EXT,
    .drmFormatModifier = DRM_FORMAT_MOD_LINEAR,
    .drmFormatModifierPlaneCount = 1, .pPlaneLayouts = &plane };
  VkExternalMemoryImageCreateInfo external = {
    VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO, .pNext = &modifier,
    .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT };
  if (dev->CreateImage (device, &(VkImageCreateInfo) {
        VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .pNext = &external,
        .imageType = VK_IMAGE_TYPE_2D, .format = sc->scanout_format,
        .extent = { sc->extent.width, sc->extent.height, 1 },
        .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT,
        .usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED }, NULL, &buf->image) != VK_SUCCESS)
    {
      ps_log ("can't create an image for the compositor GPU's buffer");
      return false;
    }

  VkMemoryRequirements req;
  dev->GetImageMemoryRequirements (device, buf->image, &req);
  VkMemoryFdPropertiesKHR fd_props = { VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR };
  if (dev->GetMemoryFdPropertiesKHR (device, VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
                                     buf->fd, &fd_props) != VK_SUCCESS)
    return false;
  int type = find_memory_type (dev, req.memoryTypeBits & fd_props.memoryTypeBits, 0);
  if (type < 0)
    {
      ps_log ("the compositor GPU's buffer can't be imported");
      return false;
    }
  int import_fd = dup (buf->fd);
  if (dev->AllocateMemory (device, &(VkMemoryAllocateInfo) {
        VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
        .pNext = &(VkMemoryDedicatedAllocateInfo) {
          VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO,
          .pNext = &(VkImportMemoryFdInfoKHR) {
            VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR,
            .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT,
            .fd = import_fd },
          .image = buf->image },
        .allocationSize = req.size, .memoryTypeIndex = type }, NULL, &buf->memory) != VK_SUCCESS)
    {
      close (import_fd);
      ps_log ("importing the compositor GPU's buffer failed");
      return false;
    }
  dev->BindImageMemory (device, buf->image, buf->memory, 0);

  VkCommandBufferAllocateInfo cmd_info = {
    VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = sc->pool,
    .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1 };
  if (dev->AllocateCommandBuffers (device, &cmd_info, &buf->cmd) != VK_SUCCESS)
    return false;
  dev->set_loader_data (device, buf->cmd);
  dev->CreateFence (device, &(VkFenceCreateInfo) { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO },
                    NULL, &buf->fence);
  if (dev->can_export_sync_fd &&
      dev->CreateSemaphore (device, &(VkSemaphoreCreateInfo) {
        VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO,
        .pNext = &(VkExportSemaphoreCreateInfo) {
          VK_STRUCTURE_TYPE_EXPORT_SEMAPHORE_CREATE_INFO,
          .handleTypes = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT } },
      NULL, &buf->semaphore) != VK_SUCCESS)
    buf->semaphore = VK_NULL_HANDLE;

  struct zwp_linux_buffer_params_v1 *params =
    zwp_linux_dmabuf_v1_create_params (sc->display->dmabuf);
  zwp_linux_buffer_params_v1_add (params, buf->fd, 0, 0, buf->stride,
                                  DRM_FORMAT_MOD_LINEAR >> 32,
                                  DRM_FORMAT_MOD_LINEAR & 0xffffffff);
  buf->wl_buffer = zwp_linux_buffer_params_v1_create_immed (params, sc->extent.width,
                                                            sc->extent.height,
                                                            sc->drm_format, 0);
  zwp_linux_buffer_params_v1_destroy (params);
  wl_buffer_add_listener (buf->wl_buffer, &buffer_listener, buf);
  return true;
}

static void
destroy_scanout_buffer (struct ps_swapchain *sc, struct scanout_buffer *buf)
{
  struct ps_device *dev = sc->dev;
  VkDevice device = dev->device;

  if (buf->wl_buffer)
    wl_buffer_destroy (buf->wl_buffer);
  if (buf->semaphore)
    dev->DestroySemaphore (device, buf->semaphore, NULL);
  if (buf->fence)
    dev->DestroyFence (device, buf->fence, NULL);
  if (buf->image)
    dev->DestroyImage (device, buf->image, NULL);
  if (buf->memory)
    dev->FreeMemory (device, buf->memory, NULL);
  if (buf->bo)
    gbm_bo_destroy (buf->bo);
  if (buf->fd >= 0)
    close (buf->fd);
}

static void
destroy_swapchain (struct ps_swapchain *sc)
{
  struct ps_device *dev = sc->dev;

  pthread_mutex_lock (&dev->queue_lock);
  dev->QueueWaitIdle (dev->queue);
  pthread_mutex_unlock (&dev->queue_lock);

  if (sc->frame_callback)
    wl_callback_destroy (sc->frame_callback);
  for (int i = 0; i < N_SCANOUT_BUFFERS; i++)
    destroy_scanout_buffer (sc, &sc->buffers[i]);
  for (uint32_t i = 0; i < sc->n_images; i++)
    {
      if (sc->images[i].image)
        dev->DestroyImage (dev->device, sc->images[i].image, NULL);
      if (sc->images[i].memory)
        dev->FreeMemory (dev->device, sc->images[i].memory, NULL);
    }
  if (sc->pool)
    dev->DestroyCommandPool (dev->device, sc->pool, NULL);
  if (sc->surface)
    wl_proxy_wrapper_destroy (sc->surface);
  if (sc->display)
    wl_display_flush (sc->display->display);
  free (sc->images);
  pthread_mutex_destroy (&sc->lock);
  free (sc);
}

/* Colour management */

static bool
color_space_supported (struct ps_display *d, VkColorSpaceKHR color_space)
{
  switch (color_space)
    {
    case VK_COLOR_SPACE_SRGB_NONLINEAR_KHR:
    /* The game describes its colours to the compositor itself (mpv) */
    case VK_COLOR_SPACE_PASS_THROUGH_EXT:
      return true;
    case VK_COLOR_SPACE_HDR10_ST2084_EXT:
      return d->color_manager && d->cm_parametric && d->cm_tf_pq && d->cm_primaries_bt2020;
    case VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT:
      return d->color_manager && d->cm_scrgb;
    default:
      return false;
    }
}

/* The colour management surface of @wl_surface, created once */
static int
color_surface_slot (struct ps_display *d, struct wl_surface *wl_surface, bool create,
                    struct wl_surface *wrapper)
{
  int free_slot = -1;

  for (int i = 0; i < MAX_COLOR_SURFACES; i++)
    {
      if (d->color_surfaces[i].wl_surface == wl_surface)
        return i;
      if (!d->color_surfaces[i].wl_surface && free_slot < 0)
        free_slot = i;
    }
  if (!create || free_slot < 0)
    return -1;
  d->color_surfaces[free_slot].wl_surface = wl_surface;
  d->color_surfaces[free_slot].cm_surface =
    wp_color_manager_v1_get_surface (d->color_manager, wrapper);
  d->color_surfaces[free_slot].has_description = false;
  return free_slot;
}

struct description_wait {
  bool ready, failed;
};

static void
description_failed (void *data, struct wp_image_description_v1 *desc, uint32_t cause,
                    const char *msg)
{
  ((struct description_wait *) data)->failed = true;
  ps_log ("the compositor refused the image description: %s", msg);
}

static void
description_ready (void *data, struct wp_image_description_v1 *desc, uint32_t identity)
{
  ((struct description_wait *) data)->ready = true;
}

static void
description_ready2 (void *data, struct wp_image_description_v1 *desc,
                    uint32_t identity_hi, uint32_t identity_lo)
{
  ((struct description_wait *) data)->ready = true;
}

static const struct wp_image_description_v1_listener description_listener = {
  description_failed, description_ready, description_ready2,
};

static uint32_t
chromaticity (float value)
{
  return (uint32_t) (value * 1000000.0f + 0.5f);
}

/* GE-Proton's Wine sets the surface's image description itself when its HDR
 * colorspace layer is active, unless WINE_WAYLAND_HDR_NATIVE hands HDR to the
 * driver. A surface can have only one colour management object, so a second
 * one from us is a protocol error that ends the game's Wayland connection. */
static bool
wine_sets_description (void)
{
  const char *layer = getenv ("WINE_HDR_COLORSPACE_LAYER");
  const char *native = getenv ("WINE_WAYLAND_HDR_NATIVE");

  return layer && strcmp (layer, "0") != 0 && !(native && strcmp (native, "0") != 0);
}

/* Sets the swapchain's colour space (and HDR metadata) on its surface, for
 * the next commit. Called with the display lock held. */
static void
apply_description (struct ps_swapchain *sc)
{
  struct ps_display *d = sc->display;
  int slot;

  sc->description_dirty = false;

  if (sc->color_space == VK_COLOR_SPACE_PASS_THROUGH_EXT)
    return;

  if (sc->color_space != VK_COLOR_SPACE_SRGB_NONLINEAR_KHR && wine_sets_description ())
    {
      static bool logged;
      if (!logged)
        ps_log ("Wine describes the surface's colours itself, leaving it to Wine");
      logged = true;
      return;
    }

  if (sc->color_space == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR)
    {
      /* Back to the default (sRGB) if an HDR swapchain set one before */
      slot = color_surface_slot (d, sc->app_surface, false, NULL);
      if (slot >= 0 && d->color_surfaces[slot].has_description)
        {
          wp_color_management_surface_v1_unset_image_description (d->color_surfaces[slot].cm_surface);
          d->color_surfaces[slot].has_description = false;
        }
      return;
    }

  struct wp_image_description_v1 *desc;
  if (sc->color_space == VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT)
    desc = wp_color_manager_v1_create_windows_scrgb (d->color_manager);
  else
    {
      struct wp_image_description_creator_params_v1 *params =
        wp_color_manager_v1_create_parametric_creator (d->color_manager);
      wp_image_description_creator_params_v1_set_tf_named (params,
        WP_COLOR_MANAGER_V1_TRANSFER_FUNCTION_ST2084_PQ);
      wp_image_description_creator_params_v1_set_primaries_named (params,
        WP_COLOR_MANAGER_V1_PRIMARIES_BT2020);

      const VkHdrMetadataEXT *m = &sc->hdr_metadata;
      if (sc->have_hdr_metadata && m->maxLuminance > 0 && m->maxLuminance > m->minLuminance)
        {
          if (d->cm_mastering)
            {
              wp_image_description_creator_params_v1_set_mastering_display_primaries (params,
                chromaticity (m->displayPrimaryRed.x), chromaticity (m->displayPrimaryRed.y),
                chromaticity (m->displayPrimaryGreen.x), chromaticity (m->displayPrimaryGreen.y),
                chromaticity (m->displayPrimaryBlue.x), chromaticity (m->displayPrimaryBlue.y),
                chromaticity (m->whitePoint.x), chromaticity (m->whitePoint.y));
            }
          wp_image_description_creator_params_v1_set_mastering_luminance (params,
            (uint32_t) (m->minLuminance * 10000.0f + 0.5f), (uint32_t) (m->maxLuminance + 0.5f));
          if (m->maxContentLightLevel > 0)
            wp_image_description_creator_params_v1_set_max_cll (params,
              (uint32_t) (m->maxContentLightLevel + 0.5f));
          if (m->maxFrameAverageLightLevel > 0 &&
              m->maxFrameAverageLightLevel <= m->maxContentLightLevel)
            wp_image_description_creator_params_v1_set_max_fall (params,
              (uint32_t) (m->maxFrameAverageLightLevel + 0.5f));
        }
      desc = wp_image_description_creator_params_v1_create (params);
    }

  struct description_wait wait = { 0 };
  wp_image_description_v1_add_listener (desc, &description_listener, &wait);
  while (!wait.ready && !wait.failed)
    if (dispatch_timeout (d, 1000) <= 0)
      break;

  if (wait.ready)
    {
      slot = color_surface_slot (d, sc->app_surface, true, sc->surface);
      if (slot >= 0)
        {
          wp_color_management_surface_v1_set_image_description (
            d->color_surfaces[slot].cm_surface, desc,
            WP_COLOR_MANAGER_V1_RENDER_INTENT_PERCEPTUAL);
          d->color_surfaces[slot].has_description = true;
          ps_dbg ("image description: %s%s",
                  sc->color_space == VK_COLOR_SPACE_EXTENDED_SRGB_LINEAR_EXT ?
                  "scRGB" : "PQ / BT.2020",
                  sc->have_hdr_metadata ? ", with the game's HDR metadata" : "");
        }
    }
  wp_image_description_v1_destroy (desc);
}

/* Immediate mode means "show it now": the compositor may tear, as a game
 * with vsync off expects. The other modes ask for vsync. Opt-in
 * (PRIME_SCANOUT_TEARING=1): Muffin holds async-hinted buffers until the
 * vertical blank without tearing, which only caps the game at the refresh
 * rate. Called with the display lock held. */
static void
apply_tearing (struct ps_swapchain *sc)
{
  struct ps_display *d = sc->display;
  static int enabled = -1;

  if (enabled < 0)
    {
      const char *env = getenv ("PRIME_SCANOUT_TEARING");
      enabled = env && !strcmp (env, "1");
    }
  bool async = enabled && sc->present_mode == VK_PRESENT_MODE_IMMEDIATE_KHR;
  int slot = -1, free_slot = -1;

  sc->tearing_dirty = false;
  if (!d->tearing_manager)
    return;

  for (int i = 0; i < MAX_COLOR_SURFACES; i++)
    {
      if (d->tearing_surfaces[i].wl_surface == sc->app_surface)
        slot = i;
      else if (!d->tearing_surfaces[i].wl_surface && free_slot < 0)
        free_slot = i;
    }
  /* A surface that never asked for tearing has no control to reset */
  if (slot < 0 && !async)
    return;
  if (slot < 0)
    {
      if (free_slot < 0)
        return;
      slot = free_slot;
      d->tearing_surfaces[slot].wl_surface = sc->app_surface;
      d->tearing_surfaces[slot].control =
        wp_tearing_control_manager_v1_get_tearing_control (d->tearing_manager, sc->surface);
    }
  wp_tearing_control_v1_set_presentation_hint (d->tearing_surfaces[slot].control,
    async ? WP_TEARING_CONTROL_V1_PRESENTATION_HINT_ASYNC
          : WP_TEARING_CONTROL_V1_PRESENTATION_HINT_VSYNC);
  ps_dbg ("presentation hint: %s", async ? "async (may tear)" : "vsync");
}

void
ps_set_hdr_metadata (struct ps_device *dev, VkSwapchainKHR handle,
                     const VkHdrMetadataEXT *metadata)
{
  struct ps_swapchain *sc = from_handle (handle);

  pthread_mutex_lock (&sc->lock);
  sc->hdr_metadata = *metadata;
  sc->hdr_metadata.pNext = NULL;
  sc->have_hdr_metadata = true;
  sc->description_dirty = true;
  pthread_mutex_unlock (&sc->lock);
}

/* VK_ERROR_FEATURE_NOT_PRESENT: not taken over, the caller goes down the chain */
VkResult
ps_create_swapchain (struct ps_device *dev, const VkSwapchainCreateInfoKHR *info,
                     const VkAllocationCallbacks *alloc, VkSwapchainKHR *out)
{
  struct ps_surface *surface = ps_surface_lookup (info->surface);
  VkFormat scanout_format;
  uint32_t drm_format;

  if (!dev->can_engage || !surface)
    return VK_ERROR_FEATURE_NOT_PRESENT;
  if (info->imageArrayLayers != 1 ||
      !map_format (info->imageFormat, info->compositeAlpha, &scanout_format, &drm_format))
    {
      ps_dbg ("format %d / %u layers: not taken over", info->imageFormat,
              info->imageArrayLayers);
      return VK_ERROR_FEATURE_NOT_PRESENT;
    }

  struct ps_display *display = get_display (surface->display);
  if (!display)
    return VK_ERROR_FEATURE_NOT_PRESENT;
  if (same_device (dev, display->main_device))
    {
      ps_dbg ("the game renders on the compositor's GPU: not taken over");
      return VK_ERROR_FEATURE_NOT_PRESENT;
    }
  if (!color_space_supported (display, info->imageColorSpace))
    {
      ps_log ("colour space %d isn't supported by the compositor: not taken over",
              info->imageColorSpace);
      return VK_ERROR_FEATURE_NOT_PRESENT;
    }

  struct ps_swapchain *sc = calloc (1, sizeof *sc);
  sc->dev = dev;
  sc->display = display;
  pthread_mutex_init (&sc->lock, NULL);
  sc->extent = info->imageExtent;
  sc->format = info->imageFormat;
  sc->scanout_format = scanout_format;
  sc->drm_format = drm_format;
  sc->present_mode = info->presentMode;
  sc->color_space = info->imageColorSpace;
  sc->app_surface = surface->wl_surface;
  sc->description_dirty = true;
  sc->tearing_dirty = true;
  for (int i = 0; i < N_SCANOUT_BUFFERS; i++)
    sc->buffers[i].fd = -1;

  sc->surface = wl_proxy_create_wrapper (surface->wl_surface);
  wl_proxy_set_queue ((struct wl_proxy *) sc->surface, display->queue);

  if (dev->CreateCommandPool (dev->device, &(VkCommandPoolCreateInfo) {
        VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
        .queueFamilyIndex = dev->queue_family }, NULL, &sc->pool) != VK_SUCCESS)
    goto fail;

  /* The game's images, in its GPU's memory */
  sc->n_images = info->minImageCount < 2 ? 2 : info->minImageCount;
  sc->images = calloc (sc->n_images, sizeof *sc->images);
  VkImageFormatListCreateInfo *format_list = NULL;
  for (const VkBaseInStructure *s = info->pNext; s; s = s->pNext)
    if (s->sType == VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO)
      format_list = (VkImageFormatListCreateInfo *) s;
  VkImageFormatListCreateInfo list_copy;
  if (format_list)
    {
      list_copy = *format_list;
      list_copy.pNext = NULL;
    }
  VkImageCreateFlags flags = 0;
  if (info->flags & VK_SWAPCHAIN_CREATE_MUTABLE_FORMAT_BIT_KHR)
    flags |= VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT | VK_IMAGE_CREATE_EXTENDED_USAGE_BIT;

  for (uint32_t i = 0; i < sc->n_images; i++)
    {
      VkImageCreateInfo image_info = {
        VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .pNext = format_list ? &list_copy : NULL,
        .flags = flags, .imageType = VK_IMAGE_TYPE_2D, .format = info->imageFormat,
        .extent = { sc->extent.width, sc->extent.height, 1 },
        .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = info->imageUsage | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
        .sharingMode = info->imageSharingMode,
        .queueFamilyIndexCount = info->queueFamilyIndexCount,
        .pQueueFamilyIndices = info->pQueueFamilyIndices,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED };
      if (dev->CreateImage (dev->device, &image_info, NULL, &sc->images[i].image) != VK_SUCCESS)
        goto fail;
      VkMemoryRequirements req;
      dev->GetImageMemoryRequirements (dev->device, sc->images[i].image, &req);
      int type = find_memory_type (dev, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
      if (type < 0 ||
          dev->AllocateMemory (dev->device, &(VkMemoryAllocateInfo) {
            VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
            .pNext = &(VkMemoryDedicatedAllocateInfo) {
              VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO,
              .image = sc->images[i].image },
            .allocationSize = req.size, .memoryTypeIndex = type },
            NULL, &sc->images[i].memory) != VK_SUCCESS)
        goto fail;
      dev->BindImageMemory (dev->device, sc->images[i].image, sc->images[i].memory, 0);
    }

  /* The buffers on the compositor's GPU */
  for (int i = 0; i < N_SCANOUT_BUFFERS; i++)
    if (!create_scanout_buffer (sc, &sc->buffers[i]))
      goto fail;
  wl_display_flush (display->display);

  pthread_mutex_lock (&table_lock);
  int slot = -1;
  for (int i = 0; i < MAX_SWAPCHAINS && slot < 0; i++)
    if (!swapchains[i])
      slot = i;
  if (slot >= 0)
    swapchains[slot] = sc;
  pthread_mutex_unlock (&table_lock);
  if (slot < 0)
    goto fail;

  ps_log ("taking over a %ux%u swapchain (%u images, %.4s, colour space %d, present mode %d): "
          "copies into the compositor GPU's buffers", sc->extent.width, sc->extent.height,
          sc->n_images, (char *) &sc->drm_format, sc->color_space, sc->present_mode);
  *out = (VkSwapchainKHR) (uintptr_t) sc;
  return VK_SUCCESS;

fail:
  ps_log ("couldn't take over the swapchain, leaving it to the driver");
  destroy_swapchain (sc);
  return VK_ERROR_FEATURE_NOT_PRESENT;
}

void
ps_destroy_swapchain (struct ps_device *dev, VkSwapchainKHR handle)
{
  struct ps_swapchain *sc = from_handle (handle);

  pthread_mutex_lock (&table_lock);
  for (int i = 0; i < MAX_SWAPCHAINS; i++)
    if (swapchains[i] == sc)
      swapchains[i] = NULL;
  pthread_mutex_unlock (&table_lock);

  struct ps_display *display = sc->display;

  pthread_mutex_lock (&display->lock);
  destroy_swapchain (sc);
  pthread_mutex_unlock (&display->lock);
}

VkResult
ps_get_swapchain_images (struct ps_device *dev, VkSwapchainKHR handle,
                         uint32_t *count, VkImage *images)
{
  struct ps_swapchain *sc = from_handle (handle);

  if (!images)
    {
      *count = sc->n_images;
      return VK_SUCCESS;
    }
  uint32_t n = *count < sc->n_images ? *count : sc->n_images;
  for (uint32_t i = 0; i < n; i++)
    images[i] = sc->images[i].image;
  *count = n;
  return n < sc->n_images ? VK_INCOMPLETE : VK_SUCCESS;
}

/* Signals @semaphore and @fence once everything already submitted on the
 * layer's queue (the copies out of the image) has finished */
static VkResult
signal_after_copies (struct ps_device *dev, VkSemaphore semaphore, VkFence fence)
{
  VkSubmitInfo submit = {
    VK_STRUCTURE_TYPE_SUBMIT_INFO,
    .signalSemaphoreCount = semaphore ? 1 : 0, .pSignalSemaphores = &semaphore };
  VkResult result;

  pthread_mutex_lock (&dev->queue_lock);
  result = dev->QueueSubmit (dev->queue, 1, &submit, fence);
  pthread_mutex_unlock (&dev->queue_lock);
  return result;
}

VkResult
ps_acquire_next_image (struct ps_device *dev, VkSwapchainKHR handle, uint64_t timeout,
                       VkSemaphore semaphore, VkFence fence, uint32_t *index)
{
  struct ps_swapchain *sc = from_handle (handle);
  int found = -1;

  pthread_mutex_lock (&sc->lock);
  for (uint32_t i = 0; i < sc->n_images && found < 0; i++)
    {
      uint32_t candidate = (sc->next_image + i) % sc->n_images;
      if (!sc->images[candidate].acquired)
        found = candidate;
    }
  if (found >= 0)
    {
      sc->images[found].acquired = true;
      sc->next_image = (found + 1) % sc->n_images;
    }
  pthread_mutex_unlock (&sc->lock);

  /* All images are with the game: only a timeout can end this */
  if (found < 0)
    return timeout ? VK_TIMEOUT : VK_NOT_READY;

  VkResult result = signal_after_copies (dev, semaphore, fence);
  if (result != VK_SUCCESS)
    return result;
  *index = found;
  return VK_SUCCESS;
}

/* A buffer the compositor has released and the GPU is done with */
static struct scanout_buffer *
find_free_buffer (struct ps_swapchain *sc)
{
  for (int i = 0; i < N_SCANOUT_BUFFERS; i++)
    {
      struct scanout_buffer *buf = &sc->buffers[i];
      if (buf->busy)
        continue;
      if (buf->fence_pending)
        {
          sc->dev->WaitForFences (sc->dev->device, 1, &buf->fence, VK_TRUE, UINT64_MAX);
          sc->dev->ResetFences (sc->dev->device, 1, &buf->fence);
          buf->fence_pending = false;
        }
      return buf;
    }
  return NULL;
}

static struct scanout_buffer *
get_free_buffer (struct ps_swapchain *sc)
{
  struct ps_display *d = sc->display;
  double deadline = now_ms () + BUFFER_WAIT_TIMEOUT_MS;
  struct scanout_buffer *buf;

  wl_display_dispatch_queue_pending (d->display, d->queue);
  while (!(buf = find_free_buffer (sc)))
    {
      int left = (int) (deadline - now_ms ());
      if (left <= 0 || dispatch_timeout (d, left) < 0)
        return NULL;
    }
  return buf;
}

static VkResult
present_one (struct ps_swapchain *sc, uint32_t index,
             uint32_t n_wait, const VkSemaphore *wait)
{
  struct ps_device *dev = sc->dev;
  struct ps_display *d = sc->display;

  pthread_mutex_lock (&d->lock);
  wl_display_dispatch_queue_pending (d->display, d->queue);

  /* FIFO: one frame per frame callback, waiting at most a while (the
   * compositor stops calling back while the window is hidden) */
  if (sc->present_mode == VK_PRESENT_MODE_FIFO_KHR ||
      sc->present_mode == VK_PRESENT_MODE_FIFO_RELAXED_KHR)
    {
      double deadline = now_ms () + FRAME_WAIT_TIMEOUT_MS;
      while (sc->frame_callback)
        {
          int left = (int) (deadline - now_ms ());
          if (left <= 0 || dispatch_timeout (d, left) < 0)
            break;
        }
    }

  struct scanout_buffer *buf = get_free_buffer (sc);
  if (!buf)
    {
      /* The frame is dropped, the swapchain carries on */
      sc->dropped++;
      if (sc->dropped == 1 || !(sc->dropped % 100))
        ps_log ("no buffer came back from the compositor in %d ms: dropped %" PRIu64 " frame(s)",
                BUFFER_WAIT_TIMEOUT_MS, sc->dropped);
      pthread_mutex_unlock (&d->lock);
      return VK_SUCCESS;
    }

  /* Copy the game's image into the compositor GPU's buffer */
  VkImage src = sc->images[index].image;
  VkImageSubresourceRange range = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1 };
  VkImageMemoryBarrier before[2] = {
    { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
      .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
      .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
      .oldLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
      .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
      .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
      .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
      .image = src, .subresourceRange = range },
    { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
      .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
      .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
      .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
      .srcQueueFamilyIndex = VK_QUEUE_FAMILY_FOREIGN_EXT,
      .dstQueueFamilyIndex = dev->queue_family,
      .image = buf->image, .subresourceRange = range },
  };
  VkImageMemoryBarrier after[2] = {
    { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
      .srcAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
      .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
      .newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
      .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
      .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
      .image = src, .subresourceRange = range },
    { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
      .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
      .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
      .newLayout = VK_IMAGE_LAYOUT_GENERAL,
      .srcQueueFamilyIndex = dev->queue_family,
      .dstQueueFamilyIndex = VK_QUEUE_FAMILY_FOREIGN_EXT,
      .image = buf->image, .subresourceRange = range },
  };
  VkImageCopy region = {
    .srcSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
    .dstSubresource = { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 },
    .extent = { sc->extent.width, sc->extent.height, 1 } };

  dev->ResetCommandBuffer (buf->cmd, 0);
  dev->BeginCommandBuffer (buf->cmd, &(VkCommandBufferBeginInfo) {
      VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
      .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT });
  dev->CmdPipelineBarrier (buf->cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                           VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 2, before);
  dev->CmdCopyImage (buf->cmd, src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                     buf->image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
  dev->CmdPipelineBarrier (buf->cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                           VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, NULL, 0, NULL, 2, after);
  dev->EndCommandBuffer (buf->cmd);

  VkPipelineStageFlags *stages = calloc (n_wait ? n_wait : 1, sizeof *stages);
  for (uint32_t i = 0; i < n_wait; i++)
    stages[i] = VK_PIPELINE_STAGE_TRANSFER_BIT;
  VkSubmitInfo submit = {
    VK_STRUCTURE_TYPE_SUBMIT_INFO,
    .waitSemaphoreCount = n_wait, .pWaitSemaphores = wait, .pWaitDstStageMask = stages,
    .commandBufferCount = 1, .pCommandBuffers = &buf->cmd,
    .signalSemaphoreCount = buf->semaphore ? 1 : 0, .pSignalSemaphores = &buf->semaphore };
  pthread_mutex_lock (&dev->queue_lock);
  VkResult result = dev->QueueSubmit (dev->queue, 1, &submit, buf->fence);
  pthread_mutex_unlock (&dev->queue_lock);
  free (stages);
  if (result != VK_SUCCESS)
    {
      pthread_mutex_unlock (&d->lock);
      return result;
    }
  buf->fence_pending = true;

  /* The compositor waits for the copy through the buffer's write fence */
  bool fenced = false;
  if (buf->semaphore)
    {
      int sync_fd = -1;
      if (dev->GetSemaphoreFdKHR (dev->device, &(VkSemaphoreGetFdInfoKHR) {
            VK_STRUCTURE_TYPE_SEMAPHORE_GET_FD_INFO_KHR, .semaphore = buf->semaphore,
            .handleType = VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT }, &sync_fd) == VK_SUCCESS)
        {
          if (sync_fd < 0)
            fenced = true; /* already signalled */
          else
            {
              struct dma_buf_import_sync_file import = { .flags = DMA_BUF_SYNC_WRITE, .fd = sync_fd };
              fenced = ioctl (buf->fd, DMA_BUF_IOCTL_IMPORT_SYNC_FILE, &import) == 0;
              if (!fenced)
                ps_dbg ("DMA_BUF_IOCTL_IMPORT_SYNC_FILE: %s", strerror (errno));
              close (sync_fd);
            }
        }
    }
  if (!fenced && dev->can_export_sync_fd)
    {
      ps_log ("can't hand the compositor a fence for the copy (sync_file export "
              "or DMA_BUF_IOCTL_IMPORT_SYNC_FILE failed): waiting on the CPU");
      dev->can_export_sync_fd = false;
    }
  if (!fenced)
    {
      dev->WaitForFences (dev->device, 1, &buf->fence, VK_TRUE, UINT64_MAX);
      dev->ResetFences (dev->device, 1, &buf->fence);
      buf->fence_pending = false;
    }

  pthread_mutex_lock (&sc->lock);
  bool dirty = sc->description_dirty;
  pthread_mutex_unlock (&sc->lock);
  if (dirty)
    apply_description (sc);
  if (sc->tearing_dirty)
    apply_tearing (sc);

  if (!sc->frame_callback)
    {
      sc->frame_callback = wl_surface_frame (sc->surface);
      wl_callback_add_listener (sc->frame_callback, &frame_listener, sc);
    }
  wl_surface_attach (sc->surface, buf->wl_buffer, 0, 0);
  wl_surface_damage (sc->surface, 0, 0, INT32_MAX, INT32_MAX);
  wl_surface_commit (sc->surface);
  wl_display_flush (d->display);
  buf->busy = true;
  sc->presents++;
  pthread_mutex_unlock (&d->lock);

  if (ps_debug)
    {
      double t = now_ms ();
      if (!sc->stats_start)
        sc->stats_start = t;
      else if (t - sc->stats_start >= 5000)
        {
          double seconds = (t - sc->stats_start) / 1000;
          ps_log ("%ux%u: %.1f presents/s, %.1f dropped/s", sc->extent.width, sc->extent.height,
                  (sc->presents - sc->stats_presents) / seconds,
                  (sc->dropped - sc->stats_dropped) / seconds);
          sc->stats_start = t;
          sc->stats_presents = sc->presents;
          sc->stats_dropped = sc->dropped;
        }
    }

  if (!sc->logged_first_present)
    {
      sc->logged_first_present = true;
      ps_dbg ("first present (copy handed over %s)", fenced ? "with a fence" : "after a CPU wait");
    }
  return VK_SUCCESS;
}

VkResult
ps_queue_present (struct ps_device *dev, VkQueue queue, const VkPresentInfoKHR *info)
{
  VkResult result = VK_SUCCESS;

  for (uint32_t i = 0; i < info->swapchainCount; i++)
    {
      struct ps_swapchain *sc = from_handle (info->pSwapchains[i]);
      uint32_t index = info->pImageIndices[i];

      pthread_mutex_lock (&sc->lock);
      sc->images[index].acquired = false;
      pthread_mutex_unlock (&sc->lock);

      /* The game's semaphores gate the first copy; the later ones follow it
       * on the same queue */
      VkResult r = present_one (sc, index,
                                i == 0 ? info->waitSemaphoreCount : 0,
                                i == 0 ? info->pWaitSemaphores : NULL);
      if (info->pResults)
        info->pResults[i] = r;
      if (r != VK_SUCCESS && result == VK_SUCCESS)
        result = r;
    }
  return result;
}
