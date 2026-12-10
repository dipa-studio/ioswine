/* Host test ICD: forward to the real Vulkan loader, removing capabilities only. */
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <vulkan/vulkan_core.h>

static bool mask(const char *name) {
    const char *mode = getenv("M2V_TEST_MASK");
    return mode && strcmp(mode, name) == 0;
}

static bool hide_clock(void) {
    return mask("clock") || mask("both") || mask("clock-bda") || mask("clock-indexing");
}

static VkResult VKAPI_CALL extensions(VkPhysicalDevice device, const char *layer,
                                      uint32_t *count, VkExtensionProperties *out) {
    if (!hide_clock() || layer)
        return vkEnumerateDeviceExtensionProperties(device, layer, count, out);

    uint32_t total = 0;
    VkResult result = vkEnumerateDeviceExtensionProperties(device, NULL, &total, NULL);
    if (result != VK_SUCCESS) return result;
    VkExtensionProperties *all = calloc(total, sizeof(*all));
    if (!all) return VK_ERROR_OUT_OF_HOST_MEMORY;
    result = vkEnumerateDeviceExtensionProperties(device, NULL, &total, all);
    if (result == VK_SUCCESS) {
        uint32_t visible = 0;
        for (uint32_t i = 0; i < total; ++i) {
            if (!strcmp(all[i].extensionName, VK_EXT_CALIBRATED_TIMESTAMPS_EXTENSION_NAME))
                continue;
            if (out && visible == *count) {
                result = VK_INCOMPLETE;
                break;
            }
            if (out) out[visible] = all[i];
            ++visible;
        }
        *count = visible;
    }
    free(all);
    return result;
}

static void VKAPI_CALL features(VkPhysicalDevice device, VkPhysicalDeviceFeatures2 *queried) {
    vkGetPhysicalDeviceFeatures2(device, queried);
    bool hide_storage8 = mask("storage8") || mask("both");
    for (VkBaseOutStructure *s = queried->pNext; s; s = s->pNext) {
        if (s->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES) {
            VkPhysicalDeviceVulkan12Features *v12 = (VkPhysicalDeviceVulkan12Features *)s;
            if (hide_storage8) v12->storageBuffer8BitAccess = VK_FALSE;
            if (mask("clock-bda")) v12->bufferDeviceAddress = VK_FALSE;
            if (mask("clock-indexing")) v12->runtimeDescriptorArray = VK_FALSE;
        }
        if (hide_storage8 && s->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_8BIT_STORAGE_FEATURES)
            ((VkPhysicalDevice8BitStorageFeatures *)s)->storageBuffer8BitAccess = VK_FALSE;
    }
}

/* An advertised EXT clock without the required host domain must still be rejected. */
static VkResult VKAPI_CALL device_domain(VkPhysicalDevice device, uint32_t *count,
                                         VkTimeDomainEXT *out) {
    (void)device;
    if (out && *count == 0) return VK_INCOMPLETE;
    if (out) *out = VK_TIME_DOMAIN_DEVICE_EXT;
    *count = 1;
    return VK_SUCCESS;
}

static VkResult VKAPI_CALL create_device(VkPhysicalDevice device, const VkDeviceCreateInfo *info,
                                         const VkAllocationCallbacks *alloc, VkDevice *out) {
    if (hide_clock()) {
        for (uint32_t i = 0; i < info->enabledExtensionCount; ++i)
            if (!strcmp(info->ppEnabledExtensionNames[i], VK_EXT_CALIBRATED_TIMESTAMPS_EXTENSION_NAME))
                return VK_ERROR_EXTENSION_NOT_PRESENT;
    }
    return vkCreateDevice(device, info, alloc, out);
}

static PFN_vkVoidFunction VKAPI_CALL device_proc(VkDevice device, const char *name) {
    if (hide_clock() && !strcmp(name, "vkGetCalibratedTimestampsEXT")) return NULL;
    return vkGetDeviceProcAddr(device, name);
}

VKAPI_ATTR PFN_vkVoidFunction VKAPI_CALL vk_icdGetInstanceProcAddr(VkInstance instance, const char *name) {
    if (!strcmp(name, "vkEnumerateDeviceExtensionProperties")) return (PFN_vkVoidFunction)extensions;
    if (!strcmp(name, "vkGetPhysicalDeviceFeatures2")) return (PFN_vkVoidFunction)features;
    if (!strcmp(name, "vkGetPhysicalDeviceCalibrateableTimeDomainsEXT")) {
        if (hide_clock()) return NULL;
        if (mask("domain")) return (PFN_vkVoidFunction)device_domain;
    }
    if (!strcmp(name, "vkCreateDevice")) return (PFN_vkVoidFunction)create_device;
    if (!strcmp(name, "vkGetDeviceProcAddr")) return (PFN_vkVoidFunction)device_proc;
    return vkGetInstanceProcAddr(instance, name);
}
