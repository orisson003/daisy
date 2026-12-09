/* Vulkan built for Linux against Debian's libvulkan-dev, run on the Mac's Vulkan (MoltenVK or a loader, when there is
   one). With one: an instance, the physical devices and their names. Without one (this test's Mac): vkCreateInstance
   answers VK_ERROR_INITIALIZATION_FAILED and vkGetInstanceProcAddr NULL, as on a Linux box with no driver - the program
   is told, it is not stopped. Either way the last line is "done" and the status 42; BAD on anything else. */
#include <vulkan/vulkan.h>
#include <stdio.h>

int main(void) {
    PFN_vkVoidFunction p = vkGetInstanceProcAddr(NULL, "vkCreateInstance");
    VkApplicationInfo app = {VK_STRUCTURE_TYPE_APPLICATION_INFO, NULL, "daisy", 1, "daisy", 1, VK_API_VERSION_1_0};
    VkInstanceCreateInfo ci = {VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, NULL, 0, &app, 0, NULL, 0, NULL};
    VkInstance inst = 0;
    VkResult r = vkCreateInstance(&ci, NULL, &inst);
    printf("vkGetInstanceProcAddr(vkCreateInstance) %s, vkCreateInstance %d\n", p ? "found" : "NULL", (int)r);
    if (r == VK_SUCCESS) {
        uint32_t n = 0; vkEnumeratePhysicalDevices(inst, &n, NULL);
        VkPhysicalDevice d[4]; if (n > 4) n = 4; vkEnumeratePhysicalDevices(inst, &n, d);
        for (uint32_t k = 0; k < n; k++) { VkPhysicalDeviceProperties pr; vkGetPhysicalDeviceProperties(d[k], &pr); printf("device %s\n", pr.deviceName); }
        if (!p || !n) printf("BAD an instance but no entry point or device\n");
        vkDestroyInstance(inst, NULL);
    } else if (r == VK_ERROR_INITIALIZATION_FAILED || r == VK_ERROR_INCOMPATIBLE_DRIVER) {
        printf("no Vulkan driver on this Mac\n");
        if (p) printf("BAD an entry point with no driver\n");
    } else printf("BAD vkCreateInstance %d\n", (int)r);
    printf("done\n");
    return 42;
}
