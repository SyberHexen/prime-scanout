/*
 * Layer plumbing: dispatch tables, device creation (the extensions and the
 * extra queue the layer needs), and routing of the swapchain calls to the
 * layer's own swapchains or down the chain.
 */
#define _GNU_SOURCE
#include <stdlib.h>
#include <string.h>
#include <sys/sysmacros.h>

#include "prime-scanout.h"

#define PS_EXPORT __attribute__ ((visibility ("default")))

bool ps_debug;

/* Small object tables keyed by the loader's dispatch pointer */
#define MAX_OBJECTS 64

static pthread_mutex_t global_lock = PTHREAD_MUTEX_INITIALIZER;
static struct { void *key; struct ps_instance *instance; } instances[MAX_OBJECTS];
static struct { void *key; struct ps_device *device; } devices[MAX_OBJECTS];
static struct ps_surface *surfaces[MAX_OBJECTS];

static void *
dispatch_key (const void *object)
{
  return *(void **) object;
}

static struct ps_instance *
instance_from_key (void *key)
{
  struct ps_instance *instance = NULL;

  pthread_mutex_lock (&global_lock);
  for (int i = 0; i < MAX_OBJECTS; i++)
    if (instances[i].key == key)
      instance = instances[i].instance;
  pthread_mutex_unlock (&global_lock);
  return instance;
}

struct ps_instance *
ps_instance_from_physical_device (VkPhysicalDevice pd)
{
  return instance_from_key (dispatch_key (pd));
}

static struct ps_device *
device_from_key (void *key)
{
  struct ps_device *device = NULL;

  pthread_mutex_lock (&global_lock);
  for (int i = 0; i < MAX_OBJECTS; i++)
    if (devices[i].key == key)
      device = devices[i].device;
  pthread_mutex_unlock (&global_lock);
  return device;
}

struct ps_surface *
ps_surface_lookup (VkSurfaceKHR surface)
{
  struct ps_surface *found = NULL;

  pthread_mutex_lock (&global_lock);
  for (int i = 0; i < MAX_OBJECTS; i++)
    if (surfaces[i] && surfaces[i]->surface == surface)
      found = surfaces[i];
  pthread_mutex_unlock (&global_lock);
  return found;
}

/* Extensions whose functions take a swapchain handle the layer doesn't
 * implement: hidden, so a game never hands one of the layer's swapchains to
 * the driver. */
static const char *hidden_extensions[] = {
  "VK_KHR_present_wait",
  "VK_KHR_present_wait2",
  "VK_KHR_present_id",
  "VK_KHR_present_id2",
  "VK_EXT_swapchain_maintenance1",
  "VK_KHR_swapchain_maintenance1",
  "VK_NV_low_latency2",
  "VK_GOOGLE_display_timing",
  "VK_EXT_present_timing",
};

static bool
is_hidden_extension (const char *name)
{
  for (size_t i = 0; i < sizeof hidden_extensions / sizeof *hidden_extensions; i++)
    if (!strcmp (name, hidden_extensions[i]))
      return true;
  return false;
}

/* What the layer's swapchains need from the device */
static const char *needed_extensions[] = {
  VK_KHR_EXTERNAL_MEMORY_FD_EXTENSION_NAME,
  VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME,
  VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME,
  VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME,
  VK_KHR_EXTERNAL_SEMAPHORE_FD_EXTENSION_NAME,
};

/* Instance */

static VKAPI_ATTR VkResult VKAPI_CALL
ps_CreateInstance (const VkInstanceCreateInfo *info,
                   const VkAllocationCallbacks *alloc,
                   VkInstance *out)
{
  VkLayerInstanceCreateInfo *chain = (VkLayerInstanceCreateInfo *) info->pNext;

  while (chain && !(chain->sType == VK_STRUCTURE_TYPE_LOADER_INSTANCE_CREATE_INFO &&
                    chain->function == VK_LAYER_LINK_INFO))
    chain = (VkLayerInstanceCreateInfo *) chain->pNext;
  if (!chain)
    return VK_ERROR_INITIALIZATION_FAILED;

  PFN_vkGetInstanceProcAddr gipa = chain->u.pLayerInfo->pfnNextGetInstanceProcAddr;
  chain->u.pLayerInfo = chain->u.pLayerInfo->pNext;

  PFN_vkCreateInstance create = (PFN_vkCreateInstance) gipa (NULL, "vkCreateInstance");
  VkResult result = create (info, alloc, out);
  if (result != VK_SUCCESS)
    return result;

  struct ps_instance *instance = calloc (1, sizeof *instance);
  instance->instance = *out;
  instance->gipa = gipa;
#define GET(name) instance->name = (PFN_vk##name) gipa (*out, "vk" #name)
  GET (DestroyInstance);
  GET (EnumerateDeviceExtensionProperties);
  GET (GetPhysicalDeviceProperties);
  GET (GetPhysicalDeviceProperties2);
  GET (GetPhysicalDeviceMemoryProperties);
  GET (GetPhysicalDeviceQueueFamilyProperties);
  GET (GetPhysicalDeviceExternalSemaphoreProperties);
  GET (CreateWaylandSurfaceKHR);
  GET (DestroySurfaceKHR);
#undef GET
  /* 1.0 instances (vkcube) have only the KHR names, if the extensions are on */
  if (!instance->GetPhysicalDeviceProperties2)
    instance->GetPhysicalDeviceProperties2 =
      (PFN_vkGetPhysicalDeviceProperties2) gipa (*out, "vkGetPhysicalDeviceProperties2KHR");

  pthread_mutex_lock (&global_lock);
  for (int i = 0; i < MAX_OBJECTS; i++)
    if (!instances[i].key)
      {
        instances[i].key = dispatch_key (*out);
        instances[i].instance = instance;
        break;
      }
  pthread_mutex_unlock (&global_lock);
  return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL
ps_DestroyInstance (VkInstance vk_instance, const VkAllocationCallbacks *alloc)
{
  void *key = dispatch_key (vk_instance);
  struct ps_instance *instance = instance_from_key (key);

  if (!instance)
    return;

  pthread_mutex_lock (&global_lock);
  for (int i = 0; i < MAX_OBJECTS; i++)
    if (instances[i].key == key)
      instances[i].key = NULL;
  pthread_mutex_unlock (&global_lock);

  instance->DestroyInstance (vk_instance, alloc);
  free (instance);
}

static VKAPI_ATTR VkResult VKAPI_CALL
ps_EnumerateDeviceExtensionProperties (VkPhysicalDevice pd, const char *layer,
                                       uint32_t *count, VkExtensionProperties *props)
{
  struct ps_instance *instance = ps_instance_from_physical_device (pd);

  if (layer && !strcmp (layer, PS_LAYER_NAME))
    {
      *count = 0;
      return VK_SUCCESS;
    }
  if (layer)
    return instance->EnumerateDeviceExtensionProperties (pd, layer, count, props);

  uint32_t n = 0;
  VkResult result = instance->EnumerateDeviceExtensionProperties (pd, NULL, &n, NULL);
  if (result != VK_SUCCESS)
    return result;
  VkExtensionProperties *all = calloc (n, sizeof *all);
  instance->EnumerateDeviceExtensionProperties (pd, NULL, &n, all);

  uint32_t kept = 0;
  for (uint32_t i = 0; i < n; i++)
    if (!is_hidden_extension (all[i].extensionName))
      all[kept++] = all[i];

  if (!props)
    {
      *count = kept;
      free (all);
      return VK_SUCCESS;
    }
  uint32_t copy = kept < *count ? kept : *count;
  memcpy (props, all, copy * sizeof *all);
  *count = copy;
  free (all);
  return copy < kept ? VK_INCOMPLETE : VK_SUCCESS;
}

static VKAPI_ATTR VkResult VKAPI_CALL
ps_CreateWaylandSurfaceKHR (VkInstance vk_instance,
                            const VkWaylandSurfaceCreateInfoKHR *info,
                            const VkAllocationCallbacks *alloc,
                            VkSurfaceKHR *out)
{
  struct ps_instance *instance = instance_from_key (dispatch_key (vk_instance));
  VkResult result = instance->CreateWaylandSurfaceKHR (vk_instance, info, alloc, out);

  if (result != VK_SUCCESS)
    return result;

  struct ps_surface *surface = calloc (1, sizeof *surface);
  surface->surface = *out;
  surface->display = info->display;
  surface->wl_surface = info->surface;

  pthread_mutex_lock (&global_lock);
  for (int i = 0; i < MAX_OBJECTS; i++)
    if (!surfaces[i])
      {
        surfaces[i] = surface;
        surface = NULL;
        break;
      }
  pthread_mutex_unlock (&global_lock);
  free (surface);
  return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL
ps_DestroySurfaceKHR (VkInstance vk_instance, VkSurfaceKHR vk_surface,
                      const VkAllocationCallbacks *alloc)
{
  struct ps_instance *instance = instance_from_key (dispatch_key (vk_instance));

  pthread_mutex_lock (&global_lock);
  for (int i = 0; i < MAX_OBJECTS; i++)
    if (surfaces[i] && surfaces[i]->surface == vk_surface)
      {
        free (surfaces[i]);
        surfaces[i] = NULL;
      }
  pthread_mutex_unlock (&global_lock);

  instance->DestroySurfaceKHR (vk_instance, vk_surface, alloc);
}

/* Device */

static bool
device_has_extension (struct ps_instance *instance, VkPhysicalDevice pd, const char *name)
{
  uint32_t n = 0;
  bool found = false;

  instance->EnumerateDeviceExtensionProperties (pd, NULL, &n, NULL);
  VkExtensionProperties *all = calloc (n, sizeof *all);
  instance->EnumerateDeviceExtensionProperties (pd, NULL, &n, all);
  for (uint32_t i = 0; i < n && !found; i++)
    found = !strcmp (all[i].extensionName, name);
  free (all);
  return found;
}

static VKAPI_ATTR VkResult VKAPI_CALL
ps_CreateDevice (VkPhysicalDevice pd, const VkDeviceCreateInfo *info,
                 const VkAllocationCallbacks *alloc, VkDevice *out)
{
  struct ps_instance *instance = ps_instance_from_physical_device (pd);
  VkLayerDeviceCreateInfo *link = (VkLayerDeviceCreateInfo *) info->pNext;
  VkLayerDeviceCreateInfo *loader_data = (VkLayerDeviceCreateInfo *) info->pNext;

  while (link && !(link->sType == VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO &&
                   link->function == VK_LAYER_LINK_INFO))
    link = (VkLayerDeviceCreateInfo *) link->pNext;
  while (loader_data && !(loader_data->sType == VK_STRUCTURE_TYPE_LOADER_DEVICE_CREATE_INFO &&
                          loader_data->function == VK_LOADER_DATA_CALLBACK))
    loader_data = (VkLayerDeviceCreateInfo *) loader_data->pNext;
  if (!link)
    return VK_ERROR_INITIALIZATION_FAILED;

  PFN_vkGetInstanceProcAddr gipa = link->u.pLayerInfo->pfnNextGetInstanceProcAddr;
  PFN_vkGetDeviceProcAddr gdpa = link->u.pLayerInfo->pfnNextGetDeviceProcAddr;
  link->u.pLayerInfo = link->u.pLayerInfo->pNext;
  PFN_vkCreateDevice create = (PFN_vkCreateDevice) gipa (instance->instance, "vkCreateDevice");

  /* The extensions the layer needs, added to the game's */
  bool have_all = true;
  const char **exts = calloc (info->enabledExtensionCount + 8, sizeof *exts);
  uint32_t n_exts = 0;
  for (uint32_t i = 0; i < info->enabledExtensionCount; i++)
    exts[n_exts++] = info->ppEnabledExtensionNames[i];
  for (size_t i = 0; i < sizeof needed_extensions / sizeof *needed_extensions; i++)
    {
      bool enabled = false;
      for (uint32_t j = 0; j < n_exts; j++)
        enabled |= !strcmp (exts[j], needed_extensions[i]);
      if (enabled)
        continue;
      if (device_has_extension (instance, pd, needed_extensions[i]))
        exts[n_exts++] = needed_extensions[i];
      else
        have_all = false;
    }

  /* One more queue in the first graphics family, for the layer's copies */
  uint32_t n_families = 0;
  instance->GetPhysicalDeviceQueueFamilyProperties (pd, &n_families, NULL);
  VkQueueFamilyProperties *families = calloc (n_families, sizeof *families);
  instance->GetPhysicalDeviceQueueFamilyProperties (pd, &n_families, families);
  uint32_t family = UINT32_MAX;
  for (uint32_t i = 0; i < n_families && family == UINT32_MAX; i++)
    if (families[i].queueFlags & VK_QUEUE_GRAPHICS_BIT)
      family = i;

  VkDeviceQueueCreateInfo *queues = calloc (info->queueCreateInfoCount + 1, sizeof *queues);
  float *priorities = NULL;
  uint32_t n_queues = info->queueCreateInfoCount, own_queue_index = 0;
  VkDeviceQueueCreateFlags own_queue_flags = 0;
  bool have_queue = false, borrowed = false;
  memcpy (queues, info->pQueueCreateInfos, n_queues * sizeof *queues);
  if (family != UINT32_MAX)
    {
      /* All entries of the family count towards its queues */
      uint32_t used = 0;
      int plain = -1, shared = -1;
      for (uint32_t i = 0; i < n_queues; i++)
        {
          if (queues[i].queueFamilyIndex != family)
            continue;
          used += queues[i].queueCount;
          if (!queues[i].flags)
            plain = i;
          else if (queues[i].flags == VK_DEVICE_QUEUE_CREATE_INTERNALLY_SYNCHRONIZED_BIT_KHR)
            shared = i;
        }

      if (used < families[family].queueCount && plain >= 0)
        {
          uint32_t count = queues[plain].queueCount;
          priorities = calloc (count + 1, sizeof *priorities);
          memcpy (priorities, queues[plain].pQueuePriorities, count * sizeof *priorities);
          priorities[count] = 1.0f;
          queues[plain].queueCount = count + 1;
          queues[plain].pQueuePriorities = priorities;
          own_queue_index = count;
          have_queue = true;
        }
      else if (used < families[family].queueCount && shared < 0)
        {
          static const float one = 1.0f;
          queues[n_queues++] = (VkDeviceQueueCreateInfo) {
            VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
            .queueFamilyIndex = family, .queueCount = 1, .pQueuePriorities = &one };
          own_queue_index = 0;
          have_queue = true;
        }
      else if (shared >= 0)
        {
          /* The game's queues are internally synchronized (VK_KHR_internally_
           * synchronized_queues): the layer can submit on one of them */
          own_queue_index = queues[shared].queueCount - 1;
          own_queue_flags = queues[shared].flags;
          have_queue = borrowed = true;
        }
    }
  free (families);

  VkDeviceCreateInfo modified = *info;
  modified.enabledExtensionCount = n_exts;
  modified.ppEnabledExtensionNames = exts;
  modified.queueCreateInfoCount = n_queues;
  modified.pQueueCreateInfos = queues;

  if (ps_debug)
    {
      for (uint32_t i = 0; i < n_queues; i++)
        ps_log ("vkCreateDevice queue info %u: family %u count %u flags 0x%x pNext %p", i,
                queues[i].queueFamilyIndex, queues[i].queueCount, queues[i].flags,
                queues[i].pNext);
      for (uint32_t i = 0; i < n_exts; i++)
        ps_log ("vkCreateDevice extension %s%s", exts[i],
                i >= info->enabledExtensionCount ? " (added)" : "");
      for (const VkBaseInStructure *p = info->pNext; p; p = p->pNext)
        ps_log ("vkCreateDevice pNext sType %d", p->sType);
    }

  VkResult result = create (pd, &modified, alloc, out);
  free (exts);
  free (queues);
  free (priorities);
  if (result != VK_SUCCESS)
    return result;

  struct ps_device *dev = calloc (1, sizeof *dev);
  dev->device = *out;
  dev->physical_device = pd;
  dev->instance = instance;
  dev->gdpa = gdpa;
  dev->set_loader_data = loader_data ? loader_data->u.pfnSetDeviceLoaderData : NULL;
  pthread_mutex_init (&dev->queue_lock, NULL);
#define PS_DEVICE_FUNC(name) dev->name = (PFN_vk##name) gdpa (*out, "vk" #name);
#include "device-funcs.h"
#undef PS_DEVICE_FUNC

  instance->GetPhysicalDeviceMemoryProperties (pd, &dev->memory_props);

  if (instance->GetPhysicalDeviceProperties2)
    {
      VkPhysicalDeviceDrmPropertiesEXT drm = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRM_PROPERTIES_EXT };
      VkPhysicalDeviceProperties2 props = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &drm };
      if (device_has_extension (instance, pd, VK_EXT_PHYSICAL_DEVICE_DRM_EXTENSION_NAME))
        {
          instance->GetPhysicalDeviceProperties2 (pd, &props);
          dev->has_drm_props = drm.hasPrimary || drm.hasRender;
          dev->primary_dev = drm.hasPrimary ? makedev (drm.primaryMajor, drm.primaryMinor) : 0;
          dev->render_dev = drm.hasRender ? makedev (drm.renderMajor, drm.renderMinor) : 0;
        }
    }

  /* Tried on the first present: the capability query of a 1.0 instance (KHR
   * names without the instance extension) can't be trusted, and a failed
   * export falls back to a CPU wait */
  dev->can_export_sync_fd = true;

  if (have_queue)
    {
      dev->queue_family = family;
      if (own_queue_flags && dev->GetDeviceQueue2)
        dev->GetDeviceQueue2 (*out, &(VkDeviceQueueInfo2) {
            VK_STRUCTURE_TYPE_DEVICE_QUEUE_INFO_2, .flags = own_queue_flags,
            .queueFamilyIndex = family, .queueIndex = own_queue_index }, &dev->queue);
      else if (!own_queue_flags)
        dev->GetDeviceQueue (*out, family, own_queue_index, &dev->queue);
      /* A borrowed queue is the game's: the loader already knows it */
      if (dev->queue && !borrowed && dev->set_loader_data)
        dev->set_loader_data (*out, dev->queue);
      have_queue = dev->queue != VK_NULL_HANDLE;
    }

  dev->can_engage = have_all && have_queue && dev->has_drm_props && dev->set_loader_data;

  VkPhysicalDeviceProperties props;
  instance->GetPhysicalDeviceProperties (pd, &props);
  ps_dbg ("device %s: %s (extensions %s, own queue %s, DRM node %s)",
          props.deviceName, dev->can_engage ? "can take over swapchains" : "passthrough",
          have_all ? "yes" : "no", have_queue ? "yes" : "no",
          dev->has_drm_props ? "yes" : "no");

  pthread_mutex_lock (&global_lock);
  for (int i = 0; i < MAX_OBJECTS; i++)
    if (!devices[i].key)
      {
        devices[i].key = dispatch_key (*out);
        devices[i].device = dev;
        break;
      }
  pthread_mutex_unlock (&global_lock);
  return VK_SUCCESS;
}

static VKAPI_ATTR void VKAPI_CALL
ps_DestroyDevice (VkDevice device, const VkAllocationCallbacks *alloc)
{
  void *key = dispatch_key (device);
  struct ps_device *dev = device_from_key (key);

  if (!dev)
    return;

  pthread_mutex_lock (&global_lock);
  for (int i = 0; i < MAX_OBJECTS; i++)
    if (devices[i].key == key)
      devices[i].key = NULL;
  pthread_mutex_unlock (&global_lock);

  dev->DestroyDevice (device, alloc);
  pthread_mutex_destroy (&dev->queue_lock);
  free (dev);
}

/* Swapchain entry points: the layer's own swapchains, or down the chain */

static VKAPI_ATTR VkResult VKAPI_CALL
ps_CreateSwapchainKHR (VkDevice device, const VkSwapchainCreateInfoKHR *info,
                       const VkAllocationCallbacks *alloc, VkSwapchainKHR *out)
{
  struct ps_device *dev = device_from_key (dispatch_key (device));
  VkResult result = ps_create_swapchain (dev, info, alloc, out);

  if (result != VK_ERROR_FEATURE_NOT_PRESENT)
    return result;

  /* Not one the layer takes over */
  VkSwapchainCreateInfoKHR down = *info;
  if (ps_is_own_swapchain (down.oldSwapchain))
    down.oldSwapchain = VK_NULL_HANDLE;
  return dev->CreateSwapchainKHR (device, &down, alloc, out);
}

static VKAPI_ATTR void VKAPI_CALL
ps_DestroySwapchainKHR (VkDevice device, VkSwapchainKHR swapchain,
                        const VkAllocationCallbacks *alloc)
{
  struct ps_device *dev = device_from_key (dispatch_key (device));

  if (ps_is_own_swapchain (swapchain))
    ps_destroy_swapchain (dev, swapchain);
  else
    dev->DestroySwapchainKHR (device, swapchain, alloc);
}

static VKAPI_ATTR VkResult VKAPI_CALL
ps_GetSwapchainImagesKHR (VkDevice device, VkSwapchainKHR swapchain,
                          uint32_t *count, VkImage *images)
{
  struct ps_device *dev = device_from_key (dispatch_key (device));

  if (ps_is_own_swapchain (swapchain))
    return ps_get_swapchain_images (dev, swapchain, count, images);
  return dev->GetSwapchainImagesKHR (device, swapchain, count, images);
}

static VKAPI_ATTR VkResult VKAPI_CALL
ps_AcquireNextImageKHR (VkDevice device, VkSwapchainKHR swapchain, uint64_t timeout,
                        VkSemaphore semaphore, VkFence fence, uint32_t *index)
{
  struct ps_device *dev = device_from_key (dispatch_key (device));

  if (ps_is_own_swapchain (swapchain))
    return ps_acquire_next_image (dev, swapchain, timeout, semaphore, fence, index);
  return dev->AcquireNextImageKHR (device, swapchain, timeout, semaphore, fence, index);
}

static VKAPI_ATTR VkResult VKAPI_CALL
ps_AcquireNextImage2KHR (VkDevice device, const VkAcquireNextImageInfoKHR *info,
                         uint32_t *index)
{
  struct ps_device *dev = device_from_key (dispatch_key (device));

  if (ps_is_own_swapchain (info->swapchain))
    return ps_acquire_next_image (dev, info->swapchain, info->timeout,
                                  info->semaphore, info->fence, index);
  return dev->AcquireNextImage2KHR (device, info, index);
}

static VKAPI_ATTR VkResult VKAPI_CALL
ps_QueuePresentKHR (VkQueue queue, const VkPresentInfoKHR *info)
{
  struct ps_device *dev = device_from_key (dispatch_key (queue));
  bool own = false, other = false;

  for (uint32_t i = 0; i < info->swapchainCount; i++)
    {
      if (ps_is_own_swapchain (info->pSwapchains[i]))
        own = true;
      else
        other = true;
    }

  if (!own)
    return dev->QueuePresentKHR (queue, info);
  if (other)
    {
      ps_log ("presenting the layer's and the driver's swapchains together is not supported");
      return VK_ERROR_SURFACE_LOST_KHR;
    }
  return ps_queue_present (dev, queue, info);
}

static VKAPI_ATTR VkResult VKAPI_CALL
ps_GetSwapchainStatusKHR (VkDevice device, VkSwapchainKHR swapchain)
{
  struct ps_device *dev = device_from_key (dispatch_key (device));

  if (ps_is_own_swapchain (swapchain))
    return VK_SUCCESS;
  return dev->GetSwapchainStatusKHR (device, swapchain);
}

static VKAPI_ATTR void VKAPI_CALL
ps_SetHdrMetadataEXT (VkDevice device, uint32_t count, const VkSwapchainKHR *swapchains,
                      const VkHdrMetadataEXT *metadata)
{
  struct ps_device *dev = device_from_key (dispatch_key (device));

  for (uint32_t i = 0; i < count; i++)
    {
      if (ps_is_own_swapchain (swapchains[i]))
        ps_set_hdr_metadata (dev, swapchains[i], &metadata[i]);
      else if (dev->SetHdrMetadataEXT)
        dev->SetHdrMetadataEXT (device, 1, &swapchains[i], &metadata[i]);
    }
}

/* Proc addresses */

static PFN_vkVoidFunction
device_intercept (const char *name)
{
#define F(n) if (!strcmp (name, "vk" #n)) return (PFN_vkVoidFunction) ps_##n;
  F (DestroyDevice)
  F (CreateSwapchainKHR)
  F (DestroySwapchainKHR)
  F (GetSwapchainImagesKHR)
  F (AcquireNextImageKHR)
  F (AcquireNextImage2KHR)
  F (QueuePresentKHR)
  F (GetSwapchainStatusKHR)
  F (SetHdrMetadataEXT)
#undef F
  return NULL;
}

/* The loader gets these static functions, never the exported names: in a
 * program linked to libvulkan those names resolve to the loader's own
 * trampolines. */
static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL
ps_GetDeviceProcAddr (VkDevice device, const char *name)
{
  PFN_vkVoidFunction f;

  if (!strcmp (name, "vkGetDeviceProcAddr"))
    return (PFN_vkVoidFunction) ps_GetDeviceProcAddr;

  struct ps_device *dev = device_from_key (dispatch_key (device));
  if (!dev)
    return NULL;

  /* Only what the device has: vkSetHdrMetadataEXT stays NULL without the
   * extension, as the game expects */
  PFN_vkVoidFunction down = dev->gdpa (device, name);
  if (!down)
    return NULL;
  f = device_intercept (name);
  return f ? f : down;
}

static VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL
ps_GetInstanceProcAddr (VkInstance vk_instance, const char *name)
{
#define F(n) if (!strcmp (name, "vk" #n)) return (PFN_vkVoidFunction) ps_##n;
  F (CreateInstance)
  F (DestroyInstance)
  F (CreateDevice)
  F (EnumerateDeviceExtensionProperties)
  F (CreateWaylandSurfaceKHR)
  F (DestroySurfaceKHR)
#undef F
  if (!strcmp (name, "vkGetInstanceProcAddr"))
    return (PFN_vkVoidFunction) ps_GetInstanceProcAddr;
  if (!strcmp (name, "vkGetDeviceProcAddr"))
    return (PFN_vkVoidFunction) ps_GetDeviceProcAddr;

  if (!vk_instance)
    return NULL;
  struct ps_instance *instance = instance_from_key (dispatch_key (vk_instance));
  if (!instance)
    return NULL;

  PFN_vkVoidFunction f = device_intercept (name);
  if (f)
    return instance->gipa (vk_instance, name) ? f : NULL;
  return instance->gipa (vk_instance, name);
}

PS_EXPORT VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL
vkGetInstanceProcAddr (VkInstance vk_instance, const char *name)
{
  return ps_GetInstanceProcAddr (vk_instance, name);
}

PS_EXPORT VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL
vkGetDeviceProcAddr (VkDevice device, const char *name)
{
  return ps_GetDeviceProcAddr (device, name);
}

PS_EXPORT VKAPI_ATTR VkResult VKAPI_CALL
vkNegotiateLoaderLayerInterfaceVersion (VkNegotiateLayerInterface *iface)
{
  const char *debug = getenv ("PRIME_SCANOUT_DEBUG");

  ps_debug = debug && *debug && strcmp (debug, "0");
  if (iface->loaderLayerInterfaceVersion > 2)
    iface->loaderLayerInterfaceVersion = 2;
  iface->pfnGetInstanceProcAddr = ps_GetInstanceProcAddr;
  iface->pfnGetDeviceProcAddr = ps_GetDeviceProcAddr;
  iface->pfnGetPhysicalDeviceProcAddr = NULL;
  return VK_SUCCESS;
}
