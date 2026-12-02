}  // namespace detail

inline void* wrap_device(IUnknown* owned_pc_ref, int version) {
    detail::dump_slot_table();   // XBGTASIX_DUMP_SLOTS=1 时打印一次，仅诊断
    static const auto vtable = detail::make_vtable(std::make_index_sequence<kDeviceSlots>{});
    auto* proxy = new (std::nothrow) detail::DeviceProxy{vtable.data(), owned_pc_ref, version};
    if (!proxy) owned_pc_ref->Release();
    return proxy;
}
