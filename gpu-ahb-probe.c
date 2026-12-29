// gpu-ahb-probe.c — Plan B feasibility probe for iDroid on K50 (Android, untrusted app context)
//
// Answers three gates, printing every line as "PROBE: ...":
//   G1  Can this app allocate big BLOB AHardwareBuffers (16M/64M/256M/512M/1G/2G)?
//   G2  Does the bundled PanVK driver expose VK_ANDROID_external_memory_android_hardware_buffer
//       (plus the dma-buf / external memory fd extensions)?
//   G3  Can a BLOB AHardwareBuffer be imported into Vulkan memory with a VkBuffer bound over it,
//       mapped and written from the CPU?
//
// Run inside the iDroid app's own uid so SELinux matches the real thing:
//   run-as dev.idroid.macosk50 sh -c 'chmod 700 files/ahb-probe; exec files/ahb-probe <driver.so>'

#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <android/hardware_buffer.h>

#define VK_USE_PLATFORM_ANDROID_KHR 1
#include <vulkan/vulkan.h>

static const uint64_t kSizes[] = { 16ull << 20, 64ull << 20, 256ull << 20,
                                   512ull << 20, 1ull << 30, 2ull << 30 };

static void try_blob(uint64_t bytes, uint64_t extra_usage, const char *tag) {
    AHardwareBuffer_Desc desc;
    memset(&desc, 0, sizeof desc);
    desc.format = AHARDWAREBUFFER_FORMAT_BLOB;
    desc.width = bytes;
    desc.height = 1;
    desc.layers = 1;
    desc.usage = AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN |
                 AHARDWAREBUFFER_USAGE_CPU_WRITE_RARELY | extra_usage;
    AHardwareBuffer *buf = NULL;
    int r = AHardwareBuffer_allocate(&desc, &buf);
    if (r == 0) {
        void *ptr = NULL;
        int lock = AHardwareBuffer_lock(buf,
                    AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN | AHARDWAREBUFFER_USAGE_CPU_WRITE_RARELY,
                    -1, NULL, &ptr);
        int touched = 0;
        if (lock == 0 && ptr) { memset(ptr, 0x5A, 4096); touched = 1; }
        int32_t fence = -1;
        if (lock == 0) AHardwareBuffer_unlock(buf, &fence);
        printf("PROBE: G1 %s 0x%llx bytes ALLOC_OK lock=%d touched=%d\n",
               tag, (unsigned long long)bytes, lock, touched);
        AHardwareBuffer_release(buf);
    } else {
        printf("PROBE: G1 %s 0x%llx bytes ALLOC_FAIL err=%d\n",
               tag, (unsigned long long)bytes, r);
    }
    fflush(stdout);
}

int main(int argc, char **argv) {
    printf("PROBE: start\n");

    // ---- G1: BLOB size ladder in the app's own uid/SELinux domain ----
    printf("PROBE: G1 BLOB size ladder (CPU-only usage)\n");
    for (size_t i = 0; i < sizeof(kSizes) / sizeof(kSizes[0]); i++)
        try_blob(kSizes[i], 0, "cpu");
    printf("PROBE: G1 BLOB size ladder (CPU + GPU_DATA_BUFFER usage)\n");
    for (size_t i = 0; i < sizeof(kSizes) / sizeof(kSizes[0]); i++)
        try_blob(kSizes[i], AHARDWAREBUFFER_USAGE_GPU_DATA_BUFFER, "gpu");

    if (argc < 2) { printf("PROBE: no driver path given, G2/G3 skipped\n"); return 0; }

    // ---- G2: the bundled driver's device extensions ----
    void *drv = dlopen(argv[1], RTLD_NOW);
    if (!drv) { printf("PROBE: FATAL dlopen(%s): %s\n", argv[1], dlerror()); return 1; }
    // PanVK 作为 Vulkan ICD 导出的是 vk_icdGetInstanceProcAddr，而非 vkGetInstanceProcAddr
    const char *gipa_sym = "vkGetInstanceProcAddr";
    PFN_vkGetInstanceProcAddr gipa = (PFN_vkGetInstanceProcAddr)dlsym(drv, "vkGetInstanceProcAddr");
    if (!gipa) {
        gipa_sym = "vk_icdGetInstanceProcAddr";
        gipa = (PFN_vkGetInstanceProcAddr)dlsym(drv, "vk_icdGetInstanceProcAddr");
    }
    if (!gipa) { printf("PROBE: FATAL no vkGetInstanceProcAddr/vk_icdGetInstanceProcAddr in driver\n"); return 1; }
    printf("PROBE: G2 gipa via %s\n", gipa_sym);
    PFN_vkEnumerateInstanceExtensionProperties enum_inst_ext =
        (PFN_vkEnumerateInstanceExtensionProperties)gipa(NULL, "vkEnumerateInstanceExtensionProperties");
    (void)enum_inst_ext;

    VkApplicationInfo app;
    memset(&app, 0, sizeof app);
    app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app.pApplicationName = "ahb-probe";
    app.apiVersion = VK_API_VERSION_1_1;
    VkInstanceCreateInfo ici;
    memset(&ici, 0, sizeof ici);
    ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ici.pApplicationInfo = &app;
    VkInstance inst = VK_NULL_HANDLE;
    VkResult vr = ((PFN_vkCreateInstance)gipa(NULL, "vkCreateInstance"))(&ici, NULL, &inst);
    if (vr != VK_SUCCESS) { printf("PROBE: FATAL vkCreateInstance=%d\n", vr); return 1; }
    printf("PROBE: G2 instance OK\n");

    PFN_vkEnumeratePhysicalDevices enum_devs =
        (PFN_vkEnumeratePhysicalDevices)gipa(inst, "vkEnumeratePhysicalDevices");
    PFN_vkGetPhysicalDeviceProperties get_props_dev =
        (PFN_vkGetPhysicalDeviceProperties)gipa(inst, "vkGetPhysicalDeviceProperties");
    PFN_vkEnumerateDeviceExtensionProperties enum_dev_ext =
        (PFN_vkEnumerateDeviceExtensionProperties)gipa(inst, "vkEnumerateDeviceExtensionProperties");
    PFN_vkGetPhysicalDeviceMemoryProperties get_mem =
        (PFN_vkGetPhysicalDeviceMemoryProperties)gipa(inst, "vkGetPhysicalDeviceMemoryProperties");

    uint32_t ndev = 0;
    enum_devs(inst, &ndev, NULL);
    if (!ndev) { printf("PROBE: FATAL no physical devices\n"); return 1; }
    VkPhysicalDevice phys[4];
    enum_devs(inst, &ndev, phys);

    VkPhysicalDeviceProperties props;
    get_props_dev(phys[0], &props);
    printf("PROBE: G2 device '%s' type=%d api=%u.%u.%u\n", props.deviceName, props.deviceType,
           VK_VERSION_MAJOR(props.apiVersion), VK_VERSION_MINOR(props.apiVersion),
           VK_VERSION_PATCH(props.apiVersion));

    uint32_t next = 0;
    enum_dev_ext(phys[0], NULL, &next, NULL);
    VkExtensionProperties *exts = malloc((next ? next : 1) * sizeof(*exts));
    enum_dev_ext(phys[0], NULL, &next, exts);
    int has_ahb = 0, has_dma_buf = 0, has_fd = 0;
    for (uint32_t i = 0; i < next; i++) {
        if (!strcmp(exts[i].extensionName, "VK_ANDROID_external_memory_android_hardware_buffer")) has_ahb = 1;
        if (!strcmp(exts[i].extensionName, "VK_EXT_external_memory_dma_buf")) has_dma_buf = 1;
        if (!strcmp(exts[i].extensionName, "VK_KHR_external_memory_fd")) has_fd = 1;
    }
    printf("PROBE: G2 %u device extensions; AHB=%d DMA_BUF=%d FD_KHR=%d\n", next, has_ahb, has_dma_buf, has_fd);
    for (uint32_t i = 0; i < next; i++) printf("PROBE: G2 ext %s v%u\n", exts[i].extensionName, exts[i].specVersion);
    fflush(stdout);

    if (!has_ahb) { printf("PROBE: G3 SKIPPED (no AHB extension on device)\n"); return 0; }

    // ---- G3: import a 64 MiB BLOB AHB, bind a buffer over it, map and write ----
    PFN_vkCreateDevice create_dev = (PFN_vkCreateDevice)gipa(inst, "vkCreateDevice");
    PFN_vkGetDeviceProcAddr get_dev_proc = (PFN_vkGetDeviceProcAddr)gipa(inst, "vkGetDeviceProcAddr");

    float prio = 1.0f;
    VkDeviceQueueCreateInfo qci;
    memset(&qci, 0, sizeof qci);
    qci.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    qci.queueFamilyIndex = 0;
    qci.queueCount = 1;
    qci.pQueuePriorities = &prio;
    const char *devexts[] = { "VK_ANDROID_external_memory_android_hardware_buffer" };
    VkDeviceCreateInfo dci;
    memset(&dci, 0, sizeof dci);
    dci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    dci.queueCreateInfoCount = 1;
    dci.pQueueCreateInfos = &qci;
    dci.enabledExtensionCount = 1;
    dci.ppEnabledExtensionNames = devexts;
    VkDevice dev = VK_NULL_HANDLE;
    vr = create_dev(phys[0], &dci, NULL, &dev);
    if (vr != VK_SUCCESS) { printf("PROBE: G3 FATAL vkCreateDevice=%d\n", vr); return 1; }

    AHardwareBuffer_Desc desc;
    memset(&desc, 0, sizeof desc);
    desc.format = AHARDWAREBUFFER_FORMAT_BLOB;
    desc.width = 64ull << 20;
    desc.height = 1;
    desc.layers = 1;
    desc.usage = AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN | AHARDWAREBUFFER_USAGE_CPU_WRITE_RARELY |
                 AHARDWAREBUFFER_USAGE_GPU_DATA_BUFFER;
    AHardwareBuffer *buf = NULL;
    if (AHardwareBuffer_allocate(&desc, &buf) != 0) {
        printf("PROBE: G3 SKIPPED (64MiB GPU_DATA_BUFFER BLOB alloc failed)\n");
        return 0;
    }

    PFN_vkGetAndroidHardwareBufferPropertiesANDROID get_ahb_props =
        (PFN_vkGetAndroidHardwareBufferPropertiesANDROID)get_dev_proc(dev, "vkGetAndroidHardwareBufferPropertiesANDROID");
    if (!get_ahb_props) { printf("PROBE: G3 FATAL no GetAndroidHardwareBufferPropertiesANDROID\n"); return 1; }

    VkAndroidHardwareBufferPropertiesANDROID ahb_props;
    memset(&ahb_props, 0, sizeof ahb_props);
    ahb_props.sType = VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_PROPERTIES_ANDROID;
    get_ahb_props(dev, buf, &ahb_props);
    printf("PROBE: G3 AHB allocationSize=%llu memoryTypeBits=0x%x\n",
           (unsigned long long)ahb_props.allocationSize, ahb_props.memoryTypeBits);

    VkPhysicalDeviceMemoryProperties mem;
    get_mem(phys[0], &mem);
    for (uint32_t i = 0; i < mem.memoryTypeCount; i++)
        printf("PROBE: G3 memtype[%u] heap=%u flags=0x%x\n", i, mem.memoryTypes[i].heapIndex,
               mem.memoryTypes[i].propertyFlags);

    int type = -1;
    for (uint32_t i = 0; i < mem.memoryTypeCount; i++) {
        if ((ahb_props.memoryTypeBits & (1u << i)) &&
            (mem.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT)) { type = (int)i; break; }
    }
    if (type < 0) for (uint32_t i = 0; i < mem.memoryTypeCount; i++)
        if (ahb_props.memoryTypeBits & (1u << i)) { type = (int)i; break; }
    if (type < 0) { printf("PROBE: G3 FATAL no common memory type\n"); return 1; }
    printf("PROBE: G3 importing via memory type %d flags=0x%x\n", type, mem.memoryTypes[type].propertyFlags);

    VkImportAndroidHardwareBufferInfoANDROID imp;
    memset(&imp, 0, sizeof imp);
    imp.sType = VK_STRUCTURE_TYPE_IMPORT_ANDROID_HARDWARE_BUFFER_INFO_ANDROID;
    imp.buffer = buf;
    VkMemoryAllocateInfo mai;
    memset(&mai, 0, sizeof mai);
    mai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    mai.allocationSize = ahb_props.allocationSize;
    mai.memoryTypeIndex = (uint32_t)type;
    mai.pNext = &imp;
    VkDeviceMemory memobj = VK_NULL_HANDLE;
    vr = ((PFN_vkAllocateMemory)get_dev_proc(dev, "vkAllocateMemory"))(dev, &mai, NULL, &memobj);
    printf("PROBE: G3 vkAllocateMemory(import AHB) = %d (%s)\n", vr, vr ? "FAIL" : "OK");
    if (vr != VK_SUCCESS) return 0;

    VkBufferCreateInfo bci;
    memset(&bci, 0, sizeof bci);
    bci.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bci.size = 1 << 20;
    bci.usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                VK_BUFFER_USAGE_UNIFORM_TEXEL_BUFFER_BIT |
                VK_BUFFER_USAGE_VERTEX_BUFFER_BIT;
    bci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    VkBuffer vbuf = VK_NULL_HANDLE;
    vr = ((PFN_vkCreateBuffer)get_dev_proc(dev, "vkCreateBuffer"))(dev, &bci, NULL, &vbuf);
    printf("PROBE: G3 vkCreateBuffer = %d\n", vr);
    if (vr == VK_SUCCESS) {
        VkMemoryRequirements req;
        ((PFN_vkGetBufferMemoryRequirements)get_dev_proc(dev, "vkGetBufferMemoryRequirements"))(dev, vbuf, &req);
        uint32_t ok = (req.memoryTypeBits >> type) & 1u;
        printf("PROBE: G3 buffer memoryTypeBits=0x%x type %d usable: %s alignment=%llu size=%llu\n",
               req.memoryTypeBits, type, ok ? "YES" : "NO",
               (unsigned long long)req.alignment, (unsigned long long)req.size);
        if (ok) {
            vr = ((PFN_vkBindBufferMemory)get_dev_proc(dev, "vkBindBufferMemory"))(dev, vbuf, memobj, 0);
            printf("PROBE: G3 vkBindBufferMemory(over imported AHB) = %d (%s)\n", vr, vr ? "FAIL" : "OK");
        }
    }

    void *pw = NULL;
    vr = ((PFN_vkMapMemory)get_dev_proc(dev, "vkMapMemory"))(dev, memobj, 0, 1 << 20, 0, &pw);
    printf("PROBE: G3 vkMapMemory = %d\n", vr);
    if (vr == VK_SUCCESS) { memset(pw, 0xA5, 4096); printf("PROBE: G3 wrote through mapping OK\n"); }

    printf("PROBE: done\n");
    fflush(stdout);
    return 0;
}
