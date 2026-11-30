/*
 * prime-scanout: a Vulkan layer that lets a game rendered on one GPU be
 * scanned out directly by the compositor's GPU.
 *
 * A display GPU can't scan out memory another GPU allocated (amdgpu refuses
 * framebuffers of imported dma-bufs), so a game rendered on a discrete GPU is
 * always composited on a monitor of the integrated one. This layer owns the
 * swapchain of such a game on Wayland: the game renders into images in its
 * GPU's memory, and each present copies the image into a buffer the
 * compositor's GPU allocated, which the compositor can then scan out.
 *
 * An explicit layer, enabled with VK_INSTANCE_LAYERS=VK_LAYER_prime_scanout:
 * the loader puts those below every implicit layer, so layers that present
 * frames of their own (lsfg-vk's frame generation) present through it.
 */
#pragma once

#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/types.h>

#define VK_USE_PLATFORM_WAYLAND_KHR
#include <vulkan/vulkan.h>
#include <vulkan/vk_layer.h>

#define PS_LAYER_NAME "VK_LAYER_prime_scanout"

extern bool ps_debug;

#define ps_log(...) do { fprintf (stderr, "prime-scanout: " __VA_ARGS__); fputc ('\n', stderr); } while (0)
#define ps_dbg(...) do { if (ps_debug) ps_log (__VA_ARGS__); } while (0)

struct ps_instance {
  VkInstance instance;
  PFN_vkGetInstanceProcAddr gipa;
  PFN_vkDestroyInstance DestroyInstance;
  PFN_vkEnumerateDeviceExtensionProperties EnumerateDeviceExtensionProperties;
  PFN_vkGetPhysicalDeviceProperties GetPhysicalDeviceProperties;
  PFN_vkGetPhysicalDeviceProperties2 GetPhysicalDeviceProperties2;
  PFN_vkGetPhysicalDeviceMemoryProperties GetPhysicalDeviceMemoryProperties;
  PFN_vkGetPhysicalDeviceQueueFamilyProperties GetPhysicalDeviceQueueFamilyProperties;
  PFN_vkGetPhysicalDeviceExternalSemaphoreProperties GetPhysicalDeviceExternalSemaphoreProperties;
  PFN_vkCreateWaylandSurfaceKHR CreateWaylandSurfaceKHR;
  PFN_vkDestroySurfaceKHR DestroySurfaceKHR;
};

struct ps_device {
  VkDevice device;
  VkPhysicalDevice physical_device;
  struct ps_instance *instance;
  PFN_vkGetDeviceProcAddr gdpa;
  PFN_vkSetDeviceLoaderData set_loader_data;

  /* Whether the device got what the layer needs (extensions, its own queue) */
  bool can_engage;
  bool has_drm_props;
  dev_t primary_dev, render_dev;
  bool can_export_sync_fd;
  VkPhysicalDeviceMemoryProperties memory_props;

  /* The layer's own queue, so it never submits on one the game uses */
  uint32_t queue_family;
  VkQueue queue;
  pthread_mutex_t queue_lock;

#define PS_DEVICE_FUNC(name) PFN_vk##name name;
#include "device-funcs.h"
#undef PS_DEVICE_FUNC
};

struct ps_surface {
  VkSurfaceKHR surface;
  struct wl_display *display;
  struct wl_surface *wl_surface;
};

struct ps_instance *ps_instance_from_physical_device (VkPhysicalDevice pd);
struct ps_surface *ps_surface_lookup (VkSurfaceKHR surface);

/* swapchain.c */
VkResult ps_create_swapchain (struct ps_device *dev,
                              const VkSwapchainCreateInfoKHR *info,
                              const VkAllocationCallbacks *alloc,
                              VkSwapchainKHR *out);
bool ps_is_own_swapchain (VkSwapchainKHR swapchain);
void ps_destroy_swapchain (struct ps_device *dev, VkSwapchainKHR swapchain);
VkResult ps_get_swapchain_images (struct ps_device *dev, VkSwapchainKHR swapchain,
                                  uint32_t *count, VkImage *images);
VkResult ps_acquire_next_image (struct ps_device *dev, VkSwapchainKHR swapchain,
                                uint64_t timeout, VkSemaphore semaphore,
                                VkFence fence, uint32_t *index);
VkResult ps_queue_present (struct ps_device *dev, VkQueue queue,
                           const VkPresentInfoKHR *info);
void ps_set_hdr_metadata (struct ps_device *dev, VkSwapchainKHR swapchain,
                          const VkHdrMetadataEXT *metadata);
