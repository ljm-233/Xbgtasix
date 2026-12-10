// 本文件只保留外壳：include + 命名空间。实际内容在 abi/partNN_*.inc，
// 按原顺序**逐字搬移**（P1：只搬不改，用 git diff --color-moved 审阅）。

// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <d3d12.h>
#include <dxgi1_4.h>
#include <windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <memory>
#include <mutex>
#include <new>
#include <string_view>
#include <utility>

#include "xbgtasix/host_stall.h"
#include "xbgtasix/page_mappings.h"
#include "xbgtasix/trace.h"

#include "descriptor_heap_abi.h"
#include "descriptor_index_table.h"
#include "root_sig.h"   // 消费端根签名剥离（blob 里的主机位）   // 句柄翻译表（描述符 CPU 句柄：arena 地址 <-> PC 堆地址）
#include "descriptor_heap_abi.h"
#include "root_sig.h"   // 消费端根签名剥离（blob 里的主机位）
#include "fence_abi.h"
#include "allocator_abi.h"
#include "guest_buffer_aliases.h"
#include "diag/device_removed.h"
#include "diag/constant_snapshot.h"
#include "pipeline_stream.h"
#include "placed_views.h"
#include "frame_events.h"
#include "present_x.h"
#include "shader_program.h"
#include "abi/config.h"   // P3：开关集中定义（必须在命名空间外）

namespace xbgtasix::d3d12 {

#include "abi/part01_core.inc"
#include "abi/part02_command_list.inc"
#include "abi/part03_queue_device.inc"
#include "abi/part04_dispatch.inc"
#include "abi/part05_vtable.inc"

}  // namespace xbgtasix::d3d12
