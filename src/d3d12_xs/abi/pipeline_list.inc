// SPDX-License-Identifier: GPL-3.0-or-later

inline constexpr auto kXboxRectList = static_cast<D3D12_PRIMITIVE_TOPOLOGY>(17);
using RootKind = ListRootValue::Kind;

inline void set_native_root_signature(CommandListProxy* self, bool compute, ID3D12RootSignature* root) {
    if (compute) self->pc->SetComputeRootSignature(root);
    else self->pc->SetGraphicsRootSignature(root);
}

inline void set_native_root_constants(CommandListProxy* self, bool compute, UINT index,
                                     UINT count, const void* values, UINT offset) {
    if (compute) self->pc->SetComputeRoot32BitConstants(index, count, values, offset);
    else self->pc->SetGraphicsRoot32BitConstants(index, count, values, offset);
}

inline void set_native_root_table(CommandListProxy* self, bool compute, UINT index, UINT64 address) {
    if (compute) self->pc->SetComputeRootDescriptorTable(index, {address});
    else self->pc->SetGraphicsRootDescriptorTable(index, {address});
}

inline void set_native_root_view(CommandListProxy* self, bool compute, RootKind kind,
                                 UINT index, UINT64 address) {
    switch (kind) {
        case RootKind::Cbv:
            if (compute) self->pc->SetComputeRootConstantBufferView(index, address);
            else self->pc->SetGraphicsRootConstantBufferView(index, address);
            break;
        case RootKind::Srv:
            if (compute) self->pc->SetComputeRootShaderResourceView(index, address);
            else self->pc->SetGraphicsRootShaderResourceView(index, address);
            break;
        case RootKind::Uav:
            if (compute) self->pc->SetComputeRootUnorderedAccessView(index, address);
            else self->pc->SetGraphicsRootUnorderedAccessView(index, address);
            break;
        default:
            break;
    }
}

inline bool translated_root_in_use(const CommandListProxy* self, bool compute) {
    return self->stream.binding && self->stream.binding->compute == compute;
}

inline void list_stream_root_signature(CommandListProxy* self, bool compute, ID3D12RootSignature* root) {
    auto& state = self->stream.roots[compute];
    if (state.signature != root) {
        state.signature = root;
        state.slots = {};
    }
    if (!translated_root_in_use(self, compute)) {
        set_native_root_signature(self, compute, root);
        state.overridden = false;
    }
}

inline void WINAPI list_set_compute_root_signature(CommandListProxy* self, ID3D12RootSignature* root) {
    list_stream_root_signature(self, true, root);
}

inline void WINAPI list_set_graphics_root_signature(CommandListProxy* self, ID3D12RootSignature* root) {
    list_stream_root_signature(self, false, root);
}

inline void list_stream_root_table(CommandListProxy* self, bool compute, UINT index,
                                  D3D12_GPU_DESCRIPTOR_HANDLE handle) {
    const UINT64 translated = translate_gpu(handle.ptr);
    if (cfg::get().placed_srv && index == 0 && self->owner &&
        self->owner->placed_views.materialize(static_cast<ID3D12Device*>(self->owner->pc), handle.ptr)) {
        static std::atomic<unsigned> seen{0};
        if (seen.fetch_add(1) < 12) xbgtasix::logf("[d3d12_xs] slot 70 copied raw SRV into root table");
    }
    auto& roots = self->stream.roots[compute].slots;
    if (index < roots.size()) {
        roots[index].kind = RootKind::Table;
        roots[index].handle = translated;
        roots[index].guest_handle = handle.ptr;
    }
    if (translated && !translated_root_in_use(self, compute))
        set_native_root_table(self, compute, index, translated);
}

inline void WINAPI list_set_compute_root_descriptor_table(CommandListProxy* self, UINT index,
                                                          D3D12_GPU_DESCRIPTOR_HANDLE handle) {
    list_stream_root_table(self, true, index, handle);
}

inline void WINAPI list_set_graphics_root_descriptor_table(CommandListProxy* self, UINT index,
                                                           D3D12_GPU_DESCRIPTOR_HANDLE handle) {
    list_stream_root_table(self, false, index, handle);
}

template <bool Compute>
void WINAPI list_root_constants(CommandListProxy* self, UINT index, UINT count,
                                 const void* values, UINT offset) {
    if (!values || !count || offset >= detail::kMaxRootWords ||
        count > detail::kMaxRootWords - offset) return;
    auto& roots = self->stream.roots[Compute].slots;
    if (index < roots.size()) {
        auto& slot = roots[index];
        if (slot.kind != RootKind::Constants) {
            slot.kind = RootKind::Constants;
            slot.valid_words = 0;
        }
        std::memcpy(slot.words.data() + offset, values, count * sizeof(UINT));
        const UINT64 mask = count == detail::kMaxRootWords ? UINT64_MAX : ((UINT64{1} << count) - 1);
        slot.valid_words |= mask << offset;
    }
    if (!translated_root_in_use(self, Compute))
        set_native_root_constants(self, Compute, index, count, values, offset);
}

template <bool Compute>
void WINAPI list_root_constant(CommandListProxy* self, UINT index, UINT value, UINT offset) {
    list_root_constants<Compute>(self, index, 1, &value, offset);
}

template <bool Compute, RootKind Kind>
void WINAPI list_root_view(CommandListProxy* self, UINT index, D3D12_GPU_VIRTUAL_ADDRESS address) {
    auto& roots = self->stream.roots[Compute].slots;
    if (index < roots.size()) {
        roots[index].kind = Kind;
        roots[index].handle = address;
    }
    if (!translated_root_in_use(self, Compute)) {
        if constexpr (Kind == RootKind::Srv || Kind == RootKind::Cbv)
            translate_guest_buffer_read(self, address, 1);
        set_native_root_view(self, Compute, Kind, index, address);
    }
}

inline void WINAPI list_set_graphics_root_srv(CommandListProxy* self, UINT index,
                                              D3D12_GPU_VIRTUAL_ADDRESS address) {
    list_root_view<false, RootKind::Srv>(self, index, address);
}

inline void restore_native_root(CommandListProxy* self, bool compute) {
    auto& root = self->stream.roots[compute];
    if (!root.overridden) return;
    set_native_root_signature(self, compute, root.signature);
    root.overridden = false;
    if (!root.signature) return;
    for (UINT index = 0; index < root.slots.size(); ++index) {
        const auto& slot = root.slots[index];
        if (slot.kind == RootKind::Constants) {
            for (UINT word = 0; word < slot.words.size(); ++word) {
                if (slot.valid_words & (UINT64{1} << word)) {
                    set_native_root_constants(self, compute, index, 1, &slot.words[word], word);
                }
            }
        } else if (slot.kind == RootKind::Table) {
            set_native_root_table(self, compute, index, slot.handle);
        } else if (slot.kind != RootKind::Unset) {
            auto address = slot.handle;
            if (slot.kind == RootKind::Srv || slot.kind == RootKind::Cbv)
                translate_guest_buffer_read(self, address, 1);
            set_native_root_view(self, compute, slot.kind, index, address);
        }
    }
}

inline void WINAPI list_set_pipeline_stream(CommandListProxy* self, ID3D12PipelineState* pso) {
    self->stream.binding = detail::pipeline_bindings(pso);
    if (self->stream.binding) {
        static std::atomic<unsigned> logged{0};
        if (logged.fetch_add(1) < 16)
            xbgtasix::logf("[d3d12_xs] slot 86 bind list=%p pso=%p rectangles=%u",
                           static_cast<void*>(self), static_cast<void*>(pso),
                           self->stream.binding->rectangles);
    }
    if (pso) self->pc->SetPipelineState(pso);
    if (!translated_root_in_use(self, false)) restore_native_root(self, false);
    if (!translated_root_in_use(self, true)) restore_native_root(self, true);
}

inline void WINAPI list_clear_state_stream(CommandListProxy* self, ID3D12PipelineState* pso) {
    self->pc->ClearState(pso);
    self->stream = {};
    self->stream.binding = detail::pipeline_bindings(pso);
    self->bound_target = {};
}

inline void WINAPI list_topology_stream(CommandListProxy* self, D3D12_PRIMITIVE_TOPOLOGY topology) {
    self->stream.topology = topology;
    if (topology != kXboxRectList) self->pc->IASetPrimitiveTopology(topology);
}

inline bool list_table_offset(const ListStreamState& state, UINT64 address, UINT& offset) {
    for (UINT i = 0; i < state.heaps.size(); ++i) {
        const auto& heap = state.heaps[i];
        if (!heap.stride || !heap.start || address < heap.start) continue;
        const UINT64 delta = address - heap.start;
        const UINT64 index = delta / heap.stride;
        if (delta % heap.stride || index >= heap.count) continue;
        offset = static_cast<UINT>(index) * (i == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER ? 16 : 32);
        return true;
    }
    return false;
}

inline bool missing_stream_root(const char* problem, UINT slot, UINT expected, UINT actual, UINT64 address = 0) {
    static std::atomic<unsigned> seen{0};
    if (seen.fetch_add(1) < 64) {
        xbgtasix::logf("[d3d12_xs] slot 86 %s guest root=%u expected=%u actual=%u addr=0x%llx",
                       problem, slot, expected, actual, static_cast<unsigned long long>(address));
    }
    return false;
}

inline D3D12_GPU_VIRTUAL_ADDRESS bind_larp_constant_tables(CommandListProxy* self,
        const detail::ShaderView& shader, const ListRootState& root, ListStreamState::Heap& heap,
        std::array<UINT, detail::kGuestRootSlots>& table_words, UINT64& indexed_tables) {
    constexpr UINT record_bytes = detail::kLarpTableRecordBytes;
    constexpr UINT max_entries = 4096;
    if (!self->owner || !heap.table_slots || !heap.guest_start || !heap.guest_stride) return 0;
    auto* allocator = detail::command_allocator_proxy(self->allocator.Get());
    if (!allocator) return 0;
    auto& scratch = allocator->table_scratch;
    auto* device = static_cast<ID3D12Device*>(self->owner->pc);
    std::array<UINT, detail::kGuestRootSlots> counts{};
    for (SIZE_T n = 0; n < shader.table_view_count; ++n) {
        const auto& view = shader.table_views[n];
        if (view.slot >= root.slots.size() || view.byte_offset % record_bytes ||
            view.byte_offset / record_bytes >= max_entries) return 0;
        counts[view.slot] = std::max(counts[view.slot], view.byte_offset / record_bytes + 1);
    }
    UINT count = 0;
    for (UINT slot = 0; slot < counts.size(); ++slot) {
        if (!counts[slot]) continue;
        if (counts[slot] > max_entries - count) return 0;
        table_words[slot] = count * record_bytes;
        count += counts[slot];
        indexed_tables |= UINT64{1} << slot;
    }

    std::array<UINT, max_entries> indices{};
    std::array<std::byte, D3D12_REQ_CONSTANT_BUFFER_ELEMENT_COUNT * 16> constants;
    for (SIZE_T n = 0; n < shader.table_view_count; ++n) {
        const auto& view = shader.table_views[n];
        const auto& slot = root.slots[view.slot];
        if (slot.kind != RootKind::Table || slot.guest_handle < heap.guest_start) return 0;
        const UINT64 available = UINT64{heap.count} * heap.guest_stride;
        const UINT64 delta = slot.guest_handle - heap.guest_start;
        if (delta >= available || available - delta < UINT64{view.byte_offset} + record_bytes) return 0;
        UINT& index = indices[(table_words[view.slot] + view.byte_offset) / record_bytes];
        if (!view.constant_bytes) {
            const UINT64 descriptor = delta + view.byte_offset;
            if (descriptor % heap.guest_stride) return 0;
            index = static_cast<UINT>(descriptor / heap.guest_stride);
            continue;
        }

        UINT64 address = 0;
        UINT bytes = 0;
        if (!detail::read_table_cbv(slot.guest_handle + view.byte_offset, view.constant_bytes, address, bytes))
            return 0;
        SIZE_T copied = 0;
        if (!ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void*>(address),
                               constants.data(), bytes, &copied) || copied != bytes) return 0;
        ID3D12Resource* upload = nullptr;
        UINT offset = 0;
        if (!scratch.store(device, constants.data(), bytes, upload, offset)) return 0;
        index = scratch.allocate(heap.table_slots, heap.native);
        if (index == UINT_MAX) return 0;
        D3D12_SHADER_RESOURCE_VIEW_DESC desc{};
        desc.Format = DXGI_FORMAT_R32_TYPELESS;
        desc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        desc.Buffer.FirstElement = offset / sizeof(UINT);
        desc.Buffer.NumElements = bytes / sizeof(UINT);
        desc.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
        auto cpu = heap.native->GetCPUDescriptorHandleForHeapStart();
        cpu.ptr += SIZE_T{index} * heap.stride;
        device->CreateShaderResourceView(upload, &desc, cpu);
    }
    ID3D12Resource* buffer = nullptr;
    UINT offset = 0;
    if (!scratch.store(device, indices.data(), count * sizeof(UINT), buffer, offset)) return 0;
    static std::atomic<unsigned> logged{0};
    if (logged.fetch_add(1, std::memory_order_relaxed) < 8)
        xbgtasix::logf("[d3d12_xs] slot 86 Larp table bound %u words with raw constants", count);
    return buffer->GetGPUVirtualAddress() + offset;
}

inline bool bind_stream_root(CommandListProxy* self, bool compute) {
    const auto& binding = self->stream.binding;
    if (!binding) return true;
    if (binding->compute != compute) return false;
    auto& root = self->stream.roots[compute];
    set_native_root_signature(self, compute, binding->root.Get());
    root.overridden = true;
    for (const auto& stage : binding->stages) {
        UINT64 biased_views = 0;
        UINT64 indexed_tables = 0;
        std::array<UINT, detail::kGuestRootSlots> table_words{};
        auto& heap = self->stream.heaps[D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV];
        D3D12_GPU_VIRTUAL_ADDRESS stage_table = 0;
        const auto* entries = stage.shader.table_views;
        const auto entry_count = stage.shader.table_view_count;
        if (entry_count && std::any_of(entries, entries + entry_count, [](const auto& view) {
                return view.constant_bytes != 0;
            })) {
            stage_table = bind_larp_constant_tables(self, stage.shader, root, heap, table_words, indexed_tables);
            if (!stage_table) return missing_stream_root("Larp raw constants unavailable", detail::kLarpTableSlot, 0, 0);
        } else {
            for (SIZE_T n = 0; n < stage.shader.table_view_count; ++n) {
                const auto& view = stage.shader.table_views[n];
                if (view.slot >= root.slots.size()) return false;
                const auto& slot = root.slots[view.slot];
                if (slot.kind != RootKind::Table ||
                    !detail::descriptor_table_word(heap.start, heap.count, heap.stride, heap.guest_stride,
                                                   slot.handle, view.byte_offset, table_words[view.slot])) {
                    return missing_stream_root("Larp table entry outside mapped texture descriptors", view.slot,
                                               view.byte_offset, heap.guest_stride, slot.handle);
                }
                indexed_tables |= UINT64{1} << view.slot;
            }
        }
        if (stage.constants != UINT_MAX) {
            std::array<UINT, detail::kMaxRootWords> values{};
            for (SIZE_T n = 0; n < stage.shader.word_count; ++n) {
                const auto& word = stage.shader.words[n];
                if (word.slot >= root.slots.size() || word.index >= values.size())
                    return missing_stream_root("root word outside title state", word.slot, word.kind, word.index);
                const auto& slot = root.slots[word.slot];
                if (word.kind == 0 && word.dword < slot.words.size()) {
                    if (slot.kind != RootKind::Constants ||
                        !(slot.valid_words & (UINT64{1} << word.dword))) {
                        return missing_stream_root("root constant unavailable", word.slot, word.kind,
                                                   static_cast<UINT>(slot.kind), word.dword);
                    }
                    values[word.index] = slot.words[word.dword];
                } else if (word.kind == 3 && slot.kind == RootKind::Table) {
                    if (indexed_tables & (UINT64{1} << word.slot)) {
                        values[word.index] = table_words[word.slot];
                    } else if (!list_table_offset(self->stream, slot.handle, values[word.index])) {
                        return missing_stream_root("root descriptor table outside bound heaps", word.slot,
                                                   word.kind, static_cast<UINT>(slot.kind), slot.handle);
                    }
                } else if (binding->root_uav_bias && word.kind == detail::kRootViewBias &&
                           slot.kind == RootKind::Uav && slot.handle && !(slot.handle & 3)) {
                    values[word.index] = static_cast<UINT>(slot.handle & 15);
                    biased_views |= UINT64{1} << word.slot;
                } else if (word.kind == 1 && slot.handle && word.dword < 2) {
                    values[word.index] = static_cast<UINT>(slot.handle >> (32 * word.dword));
                } else {
                    return missing_stream_root("root word unavailable", word.slot, word.kind,
                                               static_cast<UINT>(slot.kind), slot.handle);
                }
            }
            set_native_root_constants(self, compute, stage.constants, stage.shader.user_dwords,
                                      values.data(), 0);
        }
        for (const auto& view : stage.views) {
            if (view.kind == D3D12_ROOT_PARAMETER_TYPE_SRV && view.guest_slot == detail::kLarpTableSlot) {
                if (!indexed_tables || !self->owner) {
                    return missing_stream_root("Larp table layout unavailable", view.guest_slot,
                                               view.kind, stage.shader.table_status);
                }
                if (stage_table) {
                    set_native_root_view(self, compute, RootKind::Srv, view.host_param, stage_table);
                    continue;
                }
                if (!heap.index_table) {
                    heap.index_table = detail::descriptor_index_table(static_cast<ID3D12Device*>(self->owner->pc),
                                            heap.native, heap.count, heap.guest_stride);
                    if (!heap.index_table) return false;
                    static std::atomic<unsigned> logged{0};
                    if (logged.fetch_add(1) < 8)
                        xbgtasix::logf("[d3d12_xs] slot 86 Larp index table heap=%p count=%u guest_stride=%u",
                                       static_cast<void*>(heap.native), heap.count, heap.guest_stride);
                }
                set_native_root_view(self, compute, RootKind::Srv, view.host_param, heap.index_table);
                continue;
            }
            if (view.guest_slot >= root.slots.size())
                return missing_stream_root("shader needs a host-managed root view", view.guest_slot, view.kind, 0);
            const auto& slot = root.slots[view.guest_slot];
            const RootKind kind = view.kind == D3D12_ROOT_PARAMETER_TYPE_CBV ? RootKind::Cbv :
                                  view.kind == D3D12_ROOT_PARAMETER_TYPE_SRV ? RootKind::Srv : RootKind::Uav;
            if (slot.kind != kind || !slot.handle) {
                return missing_stream_root("root view unavailable", view.guest_slot, static_cast<UINT>(kind),
                                           static_cast<UINT>(slot.kind), slot.handle);
            }
            auto address = slot.handle;
            if (kind != RootKind::Uav && FAILED(translate_guest_buffer_read(self, address, 1))) return false;
            if (kind == RootKind::Cbv && address % D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT) {
                return missing_stream_root("root CBV address is unaligned", view.guest_slot,
                                           static_cast<UINT>(kind), static_cast<UINT>(slot.kind), address);
            }
            if (biased_views & (UINT64{1} << view.guest_slot)) address &= ~UINT64{15};
            set_native_root_view(self, compute, kind, view.host_param, address);
        }
    }
    return true;
}

inline bool prepare_stream_work(CommandListProxy* self, bool compute) {
    if (!compute && self->stream.topology == kXboxRectList) {
        if (!self->stream.binding || !self->stream.binding->rectangles) {
            static std::atomic<unsigned> unsupported{0};
            if (unsupported.fetch_add(1) < 8) xbgtasix::logf("[d3d12_xs] Xbox RECTLIST draw requires expansion");
            return false;
        }
        self->pc->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    }
    const bool ready = bind_stream_root(self, compute);
    if (self->stream.binding) {
        static std::atomic<unsigned> ready_count{0}, missing_count{0};
        const unsigned n = (ready ? ready_count : missing_count).fetch_add(1) + 1;
        if (n <= 16 || (n & (n - 1)) == 0) {
            xbgtasix::logf("[d3d12_xs] slot %u %s bindings %s list=%p count=%u",
                           self->stream.binding->root_uav_bias ? 62u : 86u,
                           compute ? "compute" : "draw", ready ? "ready" : "unavailable", self, n);
        }
    }
    return ready;
}

inline bool begin_stream_sample(CommandListProxy* self) {
    const auto& target = self->bound_target;
    if (!target.resource || self->render_sample || !self->stream.binding) return false;
    static std::array<std::atomic<UINT64>, 2> draws{};
    const auto serial = draws[target.source_slot == 127].fetch_add(1, std::memory_order_relaxed) + 1;
    if (serial > 24000 || (serial > 6 && serial % 2400 != 0)) return false;
    const auto desc = target.resource->GetDesc();
    if (desc.DepthOrArraySize != 1 || desc.MipLevels != 1) return false;
    auto sample = std::unique_ptr<ListRenderSample>(new (std::nothrow) ListRenderSample);
    auto* device = static_cast<ID3D12Device*>(self->owner->pc);
    if (!sample || !sample->pixels.initialize(device, desc, 1)) return false;
    sample->stats.begin(device, self->pc);
    sample->target = target;
    sample->topology = self->stream.topology;
    sample->serial = serial;
    self->render_sample = std::move(sample);
    return true;
}

inline void end_stream_sample(CommandListProxy* self) {
    auto& sample = *self->render_sample;
    sample.stats.end(self->pc);
    Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList7> list;
    if (FAILED(self->pc->QueryInterface(IID_PPV_ARGS(&list)))) return;
    D3D12_TEXTURE_BARRIER barrier{};
    barrier.SyncBefore = D3D12_BARRIER_SYNC_RENDER_TARGET;
    barrier.SyncAfter = D3D12_BARRIER_SYNC_COPY;
    barrier.AccessBefore = D3D12_BARRIER_ACCESS_RENDER_TARGET;
    barrier.AccessAfter = D3D12_BARRIER_ACCESS_COPY_SOURCE;
    barrier.LayoutBefore = D3D12_BARRIER_LAYOUT_RENDER_TARGET;
    barrier.LayoutAfter = D3D12_BARRIER_LAYOUT_COPY_SOURCE;
    barrier.pResource = sample.target.resource.Get();
    barrier.Subresources = {0, 1, 0, 1, 0, 1};
    D3D12_BARRIER_GROUP group{};
    group.Type = D3D12_BARRIER_TYPE_TEXTURE;
    group.NumBarriers = 1;
    group.pTextureBarriers = &barrier;
    list->Barrier(1, &group);
    sample.pixels.record(self->pc, sample.target.resource.Get(), 0);
    sample.pixels_recorded = true;
    std::swap(barrier.SyncBefore, barrier.SyncAfter);
    std::swap(barrier.AccessBefore, barrier.AccessAfter);
    std::swap(barrier.LayoutBefore, barrier.LayoutAfter);
    list->Barrier(1, &group);
}

inline void WINAPI list_draw_stream(CommandListProxy* self, UINT vertices, UINT instances,
                                    UINT first_vertex, UINT first_instance) {
    if (prepare_stream_work(self, false)) {
        const bool sample = begin_stream_sample(self);
        self->pc->DrawInstanced(vertices, instances, first_vertex, first_instance);
        if (sample) end_stream_sample(self);
    }
}

inline void WINAPI list_draw_indexed_stream(CommandListProxy* self, UINT indices, UINT instances,
                                            UINT first_index, INT base_vertex, UINT first_instance) {
    if (prepare_stream_work(self, false)) {
        const bool sample = begin_stream_sample(self);
        self->pc->DrawIndexedInstanced(indices, instances, first_index, base_vertex, first_instance);
        if (sample) end_stream_sample(self);
    }
}

inline void WINAPI list_dispatch_stream(CommandListProxy* self, UINT x, UINT y, UINT z) {
    if (prepare_stream_work(self, true)) self->pc->Dispatch(x, y, z);
}

inline void WINAPI list_execute_indirect_stream(CommandListProxy* self, ID3D12CommandSignature* signature,
        UINT count, ID3D12Resource* arguments, UINT64 offset, ID3D12Resource* count_buffer, UINT64 count_offset) {
    if (self->stream.binding && self->stream.binding->root_uav_bias) {
        static std::atomic<bool> logged{false};
        if (!logged.exchange(true)) xbgtasix::logf("[d3d12_xs] slot 62 translated PSO requires direct dispatch");
        return;
    }
    forward_list_slot<61>(self, reinterpret_cast<uintptr_t>(signature), count,
                          reinterpret_cast<uintptr_t>(arguments), offset,
                          reinterpret_cast<uintptr_t>(count_buffer), count_offset);
}
