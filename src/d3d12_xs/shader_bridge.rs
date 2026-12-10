// SPDX-License-Identifier: GPL-3.0-or-later
//! Borrowed views into translated shaders for the native D3D12 shim.
//! The cache owns every returned view until the shim is unloaded.

use std::collections::HashMap;
use std::ffi::c_char;
use std::panic::catch_unwind;
use std::ptr;
use std::sync::{Mutex, OnceLock};

use victory_shader::dxbc::{Container, FourCC};
use victory_shader::emit::{self, HostShader};
use victory_shader::native::{HwStage, RootType};
#[cfg(feature = "larp")]
use victory_shader::native::ResourceType;

const S_OK: i32 = 0;
const S_FALSE: i32 = 1;
const E_FAIL: i32 = 0x80004005u32 as i32;
const E_INVALIDARG: i32 = 0x80070057u32 as i32;
const E_NOTIMPL: i32 = 0x80004001u32 as i32;
const MAX_SHADER_BYTES: usize = 16 << 20;

#[repr(C)]
struct RootWord {
    index: u32,
    slot: u32,
    kind: u32,
    dword: u32,
}

#[repr(C)]
struct TableView {
    slot: u32,
    byte_offset: u32,
    constant_bytes: u32,
}

#[repr(C)]
struct Sampler {
    filter: u32,
    address: [u32; 3],
    bias: f32,
    anisotropy: u32,
    comparison: u32,
    border: u32,
    min_lod: f32,
    max_lod: f32,
}

#[repr(C)]
pub struct ShaderView {
    code: *const u8,
    code_size: usize,
    words: *const RootWord,
    word_count: usize,
    samplers: *const Sampler,
    sampler_count: usize,
    cbvs: *const u8,
    cbv_count: usize,
    srvs: *const u8,
    srv_count: usize,
    uavs: *const u8,
    uav_count: usize,
    user_dwords: u32,
    table_status: u32,
    table_views: *const TableView,
    table_view_count: usize,
}

struct Translation {
    shader: HostShader,
    words: Vec<RootWord>,
    samplers: Vec<Sampler>,
    table_views: Vec<TableView>,
    table_status: u32,
}

#[cfg(feature = "larp")]
fn fixed_table_views(shader: &HostShader, code: &[u8]) -> (Vec<TableView>, u32) {
    if !shader.root_srvs.contains(&emit::SLOT_TABLES) { return (Vec::new(), 0); }
    let unsupported = u32::from(!shader.root_indexed_views.is_empty())
        | (u32::from(!shader.half_views.is_empty()) << 1)
        | (u32::from(shader.constant_reads.iter().any(|&(_, _, _, computed)| computed != 0)) << 2)
        | (u32::from(shader.slot_views.iter().any(|&(_, entry)| entry == emit::EVERY_ENTRY)) << 3);
    let Some(program) = Container::parse(code).ok()
        .and_then(|c| c.part(FourCC::DXIL).and_then(|p| victory_shader::native_programs(p.data).ok()))
        .and_then(|programs| programs.into_iter().find(|p| p.stage == shader.stage)) else {
        return (Vec::new(), unsupported | 16);
    };
    let entries = program.used.iter().filter(|u| u.root == RootType::Table && u.kind != ResourceType::Sampler)
        .map(|u| {
            let constant_bytes = match u.kind {
                ResourceType::Srv if u.dwords == 8 => 0,
                ResourceType::Cbv if u.dwords == 4 && u.stride == 0 => {
                    shader.constant_reads.iter()
                        .find(|&&(slot, offset, _, _)| slot == u.slot && offset == u.table_offset_dwords)
                        .map(|&(_, _, span, _)| span).filter(|&span| span != 0)?
                }
                _ => return None,
            };
            Some(TableView { slot: u.slot.into(), byte_offset: u.table_offset_dwords.checked_mul(4)?,
                             constant_bytes })
        })
        .collect::<Option<Vec<_>>>();
    match entries {
        Some(views) if unsupported == 0 && !views.is_empty() => (views, 0),
        Some(views) => (Vec::new(), unsupported | if views.is_empty() { 64 } else { 0 }),
        None => (Vec::new(), unsupported | 32),
    }
}

impl Translation {
    fn new(shader: HostShader, _code: &[u8]) -> Self {
        let words = shader.user_data.iter().map(|word| RootWord {
            index: word.index,
            slot: u32::from(word.slot),
            kind: match word.root {
                RootType::Constants => 0,
                RootType::Descriptor => 1,
                RootType::Table => 3,
                RootType::ImmediateSampler => 4,
                RootType::ResourceHeap => 5,
                RootType::SamplerHeap => 6,
                RootType::Other(kind) => kind,
            },
            dword: word.dword,
        }).collect();
        let samplers = shader.static_samplers.iter().map(|s| Sampler {
            #[cfg(not(feature = "larp"))]
            filter: s.filter_for_host(false),
            #[cfg(feature = "larp")]
            filter: s.filter,
            address: s.address,
            #[cfg(not(feature = "larp"))]
            bias: s.mip_lod_bias_for_host(),
            #[cfg(feature = "larp")]
            bias: s.mip_lod_bias,
            anisotropy: s.max_anisotropy,
            comparison: s.comparison,
            border: s.border,
            min_lod: s.min_lod,
            max_lod: s.max_lod,
        }).collect();
        #[cfg(feature = "larp")]
        let (table_views, table_status) = fixed_table_views(&shader, _code);
        #[cfg(not(feature = "larp"))]
        let (table_views, table_status) = (Vec::new(), 0);
        Self { shader, words, samplers, table_views, table_status }
    }

    fn view(&self) -> ShaderView {
        let s = &self.shader;
        ShaderView {
            code: s.dxil.as_ptr(),
            code_size: s.dxil.len(),
            words: self.words.as_ptr(),
            word_count: self.words.len(),
            samplers: self.samplers.as_ptr(),
            sampler_count: self.samplers.len(),
            cbvs: s.root_cbvs.as_ptr(),
            cbv_count: s.root_cbvs.len(),
            srvs: s.root_srvs.as_ptr(),
            srv_count: s.root_srvs.len(),
            uavs: s.root_uavs.as_ptr(),
            uav_count: s.root_uavs.len(),
            user_dwords: s.user_data_dwords(),
            table_status: self.table_status,
            table_views: self.table_views.as_ptr(),
            table_view_count: self.table_views.len(),
        }
    }
}

enum Cached {
    Native,
    Translated(Box<Translation>),
    Unsupported(String),
}

type Cache = HashMap<Vec<u8>, Cached>;
static SHADERS: [OnceLock<Mutex<Cache>>; 3] = [const { OnceLock::new() }; 3];

type Rectangles = HashMap<(usize, usize), Result<Box<[u8]>, String>>;
static RECTANGLES: OnceLock<Mutex<Rectangles>> = OnceLock::new();

fn translate(code: &[u8], stage: HwStage) -> Cached {
    if let Ok(container) = Container::parse(code) {
        let xbox_part = container.part(FourCC(*b"ACCC")).is_some();
        let pc_dxil = container.part(FourCC::DXIL).is_some_and(|part| {
            part.data.windows(4).any(|word| word == b"BC\xc0\xde")
                && !victory_shader::native_programs(part.data).is_ok_and(|p| !p.is_empty())
        });
        if !xbox_part && (pc_dxil
            || container.part(FourCC(*b"SHDR")).is_some()
            || container.part(FourCC(*b"SHEX")).is_some())
        {
            return Cached::Native;
        }
    }
    match emit::translate(code) {
        Ok(shader) if shader.stage == stage => Cached::Translated(Box::new(Translation::new(shader, code))),
        Ok(_) => Cached::Unsupported("shader does not match its pipeline stage".into()),
        Err(err) => Cached::Unsupported(err.to_string()),
    }
}

fn copy_error(error: *mut c_char, capacity: usize, message: &str) {
    if !error.is_null() && capacity != 0 {
        let size = message.len().min(capacity - 1);
        // SAFETY: the shim supplies a writable buffer of this capacity.
        unsafe {
            ptr::copy_nonoverlapping(message.as_ptr().cast(), error, size);
            error.add(size).write(0);
        }
    }
}

/// # Safety
/// The code and output arguments point to readable shader bytes and writable
/// view storage. A non-null error buffer is writable for its given capacity.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn xbgtasix_translate_shader(
    code: *const u8, size: usize, kind: u32, out: *mut ShaderView,
    error: *mut c_char, capacity: usize,
) -> i32 {
    if code.is_null() || size == 0 || size > MAX_SHADER_BYTES || out.is_null() {
        return E_INVALIDARG;
    }
    let (index, stage) = match kind {
        1 => (0, HwStage::Vs),
        2 => (1, HwStage::Ps),
        6 => (2, HwStage::Cs),
        _ => return E_NOTIMPL,
    };
    // SAFETY: the shim validated the source span and keeps it live for the call.
    let code = unsafe { std::slice::from_raw_parts(code, size) };
    let cache = SHADERS[index].get_or_init(|| Mutex::new(HashMap::new()));
    let lock = || cache.lock().unwrap_or_else(|err| err.into_inner());
    let write = |result: &Cached| {
        match result {
            Cached::Native => S_FALSE,
            Cached::Translated(shader) => {
                // SAFETY: the shim supplies writable space for one ShaderView.
                unsafe { out.write(shader.view()); }
                S_OK
            }
            Cached::Unsupported(reason) => {
                copy_error(error, capacity, reason);
                E_NOTIMPL
            }
        }
    };
    if let Some(result) = lock().get(code) {
        return write(result);
    }
    // A shader translation can run in parallel with requests for other shaders.
    // The second lookup also resolves concurrent requests for the same shader.
    match catch_unwind(|| translate(code, stage)) {
        Ok(result) => write(lock().entry(code.to_vec()).or_insert(result)),
        Err(_) => {
            copy_error(error, capacity, "shader translator panicked");
            E_FAIL
        }
    }
}

/// # Safety
/// The input views are translations returned by this shim and live in its
/// cache. The output arguments point to writable pointer and size storage.
#[unsafe(no_mangle)]
pub unsafe extern "C" fn xbgtasix_rectangle_shader(
    vertex: *const ShaderView, pixel: *const ShaderView, code: *mut *const u8, size: *mut usize,
    error: *mut c_char, capacity: usize,
) -> i32 {
    if vertex.is_null() || pixel.is_null() || code.is_null() || size.is_null() {
        return E_INVALIDARG;
    }
    // SAFETY: the shim provides valid views into the shader cache.
    let (vs, ps) = unsafe { (&*vertex, &*pixel) };
    if vs.code.is_null() || vs.code_size == 0 {
        return E_INVALIDARG;
    }
    let cache = RECTANGLES.get_or_init(|| Mutex::new(HashMap::new()));
    let lock = || cache.lock().unwrap_or_else(|err| err.into_inner());
    let key = (vs.code as usize, ps.code as usize);
    let write = |result: &Result<Box<[u8]>, String>| {
        match result {
            Ok(bytes) => {
                // SAFETY: the output pointers are supplied by the shim.
                unsafe {
                    code.write(bytes.as_ptr());
                    size.write(bytes.len());
                }
                S_OK
            }
            Err(reason) => {
                copy_error(error, capacity, reason);
                E_NOTIMPL
            }
        }
    };
    if let Some(result) = lock().get(&key) {
        return write(result);
    }
    // SAFETY: the cache owns the translation data for the life of the shim.
    let (vs, ps) = unsafe {
        (std::slice::from_raw_parts(vs.code, vs.code_size),
         (!ps.code.is_null()).then(|| std::slice::from_raw_parts(ps.code, ps.code_size)))
    };
    match catch_unwind(|| emit::rect_list_gs(vs, ps)) {
        Ok(result) => {
            let result = result.map(Vec::into_boxed_slice).map_err(|err| err.to_string());
            write(lock().entry(key).or_insert(result))
        }
        Err(_) => {
            copy_error(error, capacity, "rectangle shader generator panicked");
            E_FAIL
        }
    }
}
