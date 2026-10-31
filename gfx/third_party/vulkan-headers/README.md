# Vulkan-Headers (types only)

Khronos Vulkan-Headers at commit `c46850864f4661461b0f6cb9922c058ffea4915e` (fetched 2026-10-14):
`include/vulkan/vulkan_core.h`, `include/vulkan/vk_platform.h`, `include/vk_video/*.h`, `LICENSE.md`
(Apache-2.0 OR MIT). Nothing else from the repository (no loader, no WSI headers, no registry).

Purpose (METAL_DESIGN §1.2, option a): AnyPS5's API-neutral headers use `VkFormat`, `VkCompareOp`,
`VkViewport`... as value types. The native Metal build puts `types-only/` first on the include path;
its `vulkan/vulkan.h` includes only `vulkan_core.h` with `VK_NO_PROTOTYPES`, so no Vulkan function is
declared and none can be called or linked. The Mac build adds a link check (`nm -u` shows no `_vk`
symbol, `otool -L` no libvulkan/libMoltenVK; item GX-NOVK-LINKCHECK).
