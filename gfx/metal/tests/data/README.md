# tests/data

- `vulkan_core.h`: Khronos Vulkan-Headers `include/vulkan/vulkan_core.h` (main branch, fetched
  2026-10-14; Apache-2.0 OR MIT, see the file's SPDX line). Used **only** by `tests/check_vk_values.py`
  to prove that the Vulkan enum numbers in `core/ApiValues.hpp` equal Khronos' values. It is never
  included by C++ code, never compiled and never linked (the no-run-time-translation rule: no Vulkan in the product).
