// SPDX-License-Identifier: MIT
//! Consumer-side rotated framebuffer IOSurface support for runtime v2 (iOS 26 landscape rotation).
//!
//! On iOS 26 (23G90), QuartzCore `CA::OGL::MetalContext::set_destination_iosurface` wraps a
//! portrait display IOSurface (e.g. 1216x2688, bytesPerRow = 4864) with a swapped landscape
//! descriptor (`2688x1216`, `framebufferOnly = YES`, `rotation = 3`). Upstream runtime v2 does
//! not implement Metal's `rotation` SPI, so this module backs rotated framebuffer textures with
//! an unrotated private twin texture of logical extent `W x H` and turns texels between the twin
//! and the underlying IOSurface buffer on GPU via the `rotate_surface` compute kernel in the
//! same command buffer.

use crate::library::Library;
use crate::pipelines::ComputePipelineState;
use crate::resources::{Buffer, ResourceOptions};
use crate::texture::TextureDescriptor;
use metal2vulkan::metal::{PixelFormat, TextureType};
use metal2vulkan::pipeline::{ComputePipelineDescriptor, StageSource};
use metal2vulkan_runtime as rt;
use std::sync::{Arc, Mutex};

/// Assembled AIR bitcode of `shaders/rotate_surface.ll`.
static ROTATE_SURFACE_AIR: &[u8] = include_bytes!(env!("NMB_ROTATE_AIR"));

/// Metal's linear plane alignment for rotated IOSurfaces (16 bytes).
pub const LINEAR_ALIGNMENT: u64 = 16;

/// Validated layout of a rotated framebuffer texture over an IOSurface buffer.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct RotatedPlan {
    pub rotation: u8,
    pub logical_width: u32,
    pub logical_height: u32,
    pub stored_width: u32,
    pub stored_height: u32,
    pub bytes_per_pixel: u64,
    pub offset: u64,
    pub bytes_per_row: u64,
    pub stored_end: u64,
    /// True when `bytes_per_row < logical_width * bytes_per_pixel` (iOS quarter-turn landscape
    /// framebuffer over portrait IOSurface); direct CPU/blit row access must be refused.
    pub row_pitch_short: bool,
}

/// Whether `rotation` is a quarter turn (90/270 deg), swapping stored width and height.
pub fn is_quarter_turn(rotation: u8) -> bool {
    matches!(rotation, 1 | 3 | 4)
}

/// Extent stored in the underlying IOSurface plane for logical `[width, height]` at `rotation`.
pub fn stored_extent(rotation: u8, [width, height]: [u32; 2]) -> [u32; 2] {
    if is_quarter_turn(rotation) {
        [height, width]
    } else {
        [width, height]
    }
}

/// Supported texel byte width (4 or 8 bytes) for GPU `rotate_surface` word transfers.
pub fn rotated_bpp(format: PixelFormat) -> Option<u64> {
    match format {
        PixelFormat::BGRA8Unorm
        | PixelFormat::BGRA8UnormSRGB
        | PixelFormat::RGBA8Unorm
        | PixelFormat::RGBA8UnormSRGB
        | PixelFormat::RGB10A2Unorm
        | PixelFormat::BGR10A2Unorm
        | PixelFormat::BGR10XR
        | PixelFormat::BGR10XRSRGB => Some(4),
        PixelFormat::RGBA16Float
        | PixelFormat::RGBA16Unorm
        | PixelFormat::BGRA10XR
        | PixelFormat::BGRA10XRSRGB => Some(8),
        _ => None,
    }
}

/// Validate a rotated IOSurface plane texture.
///
/// When `allow_stored_row_pitch` is true (iOS), `bytes_per_row` is validated against the stored
/// extent (`stored_w * bpp`) rather than the pre-rotation logical width (`logical_w * bpp`),
/// allowing iOS 26 QuartzCore's `2688x1216 rotation=3` framebuffer over a `1216x2688` IOSurface
/// while still rejecting short stored pitches, unaligned pitches, 180-degree short pitches, and
/// truncated buffers.
pub fn plan_rotated_surface(
    desc: &TextureDescriptor,
    offset: u64,
    bytes_per_row: u64,
    buffer_len: u64,
    allow_stored_row_pitch: bool,
) -> Result<RotatedPlan, String> {
    let rotation = u8::try_from(desc.rotation)
        .ok()
        .filter(|&r| (1..=4).contains(&r))
        .ok_or_else(|| format!("invalid rotated texture rotation {}", desc.rotation))?;
    if !desc.framebuffer_only {
        return Err("rotated texture must be framebufferOnly".into());
    }
    if desc.texture_type != TextureType::Type2D
        || desc.depth != 1
        || desc.mipmap_level_count != 1
        || desc.sample_count != 1
        || desc.array_length != 1
    {
        return Err("rotated texture must be single-level 2D single-sample".into());
    }
    let width = u32::try_from(desc.width)
        .ok()
        .filter(|&w| w > 0)
        .ok_or_else(|| "invalid rotated texture width".to_owned())?;
    let height = u32::try_from(desc.height)
        .ok()
        .filter(|&h| h > 0)
        .ok_or_else(|| "invalid rotated texture height".to_owned())?;
    let bpp = rotated_bpp(desc.pixel_format)
        .ok_or_else(|| format!("unsupported rotated texture pixel format {:?}", desc.pixel_format))?;
    if !offset.is_multiple_of(LINEAR_ALIGNMENT)
        || !bytes_per_row.is_multiple_of(LINEAR_ALIGNMENT)
        || !offset.is_multiple_of(bpp)
        || !bytes_per_row.is_multiple_of(bpp)
    {
        return Err(format!(
            "unaligned rotated texture layout: offset={offset} bytes_per_row={bytes_per_row}"
        ));
    }
    let logical_row = u64::from(width)
        .checked_mul(bpp)
        .ok_or_else(|| "rotated logical row overflow".to_owned())?;
    if !allow_stored_row_pitch && bytes_per_row < logical_row {
        return Err(format!(
            "rotated texture row pitch {bytes_per_row} shorter than logical row {logical_row}"
        ));
    }
    let [stored_width, stored_height] = stored_extent(rotation, [width, height]);
    let stored_row = u64::from(stored_width)
        .checked_mul(bpp)
        .ok_or_else(|| "rotated stored row overflow".to_owned())?;
    if bytes_per_row < stored_row {
        return Err(format!(
            "rotated texture row pitch {bytes_per_row} shorter than stored row {stored_row}"
        ));
    }
    let stored_end = u64::from(stored_height - 1)
        .checked_mul(bytes_per_row)
        .and_then(|s| s.checked_add(stored_row))
        .and_then(|s| s.checked_add(offset))
        .ok_or_else(|| "rotated stored span overflow".to_owned())?;
    if stored_end > buffer_len {
        return Err(format!(
            "rotated texture stored span {stored_end} exceeds buffer length {buffer_len}"
        ));
    }
    Ok(RotatedPlan {
        rotation,
        logical_width: width,
        logical_height: height,
        stored_width,
        stored_height,
        bytes_per_pixel: bpp,
        offset,
        bytes_per_row,
        stored_end,
        row_pitch_short: bytes_per_row < logical_row,
    })
}

/// Lazily compiled `rotate_surface` compute pipeline cached per device.
pub struct Rotator {
    pipeline: Mutex<Option<ComputePipelineState>>,
    prewarm_started: std::sync::atomic::AtomicBool,
}

impl Default for Rotator {
    fn default() -> Self {
        Self::new()
    }
}

impl Rotator {
    pub fn new() -> Self {
        Self {
            pipeline: Mutex::new(None),
            prewarm_started: std::sync::atomic::AtomicBool::new(false),
        }
    }

    pub fn prewarm_async(&self, registry: std::sync::Weak<crate::archive::Registry>, device: rt::Device) {
        if self.prewarm_started.swap(true, std::sync::atomic::Ordering::AcqRel) {
            return;
        }
        let _ = std::thread::Builder::new()
            .name("nmb-rotator-warm".into())
            .spawn(move || {
                if let Some(reg) = registry.upgrade() {
                    let _ = reg.rotator.pipeline(&device);
                }
            });
    }

    pub fn pipeline(&self, device: &rt::Device) -> Result<ComputePipelineState, String> {
        let mut guard = self.pipeline.lock().unwrap_or_else(|e| e.into_inner());
        if let Some(ref p) = *guard {
            return Ok(p.clone());
        }
        let library = Library::from_air(ROTATE_SURFACE_AIR)
            .map_err(|e| format!("rotate_surface air: {e:?}"))?;
        let function = library
            .new_function_with_name("rotate_surface")
            .map_err(|e| format!("rotate_surface fn: {e:?}"))?;
        let descriptor =
            ComputePipelineDescriptor::new(StageSource::Function(function.function_descriptor()));
        let state = crate::pipelines::compute(device, &descriptor)?;
        *guard = Some(state.clone());
        Ok(state)
    }
}

/// Underlying IOSurface buffer + private staging buffer bound to a rotated twin texture.
pub struct RotatedSurface {
    pub surface_buffer: Buffer,
    pub staging_buffer: Buffer,
    pub plan: RotatedPlan,
}

impl RotatedSurface {
    pub fn new(device: &rt::Device, surface_buffer: Buffer, plan: RotatedPlan) -> Result<Self, String> {
        let logical_bytes = u64::from(plan.logical_width)
            .checked_mul(u64::from(plan.logical_height))
            .and_then(|px| px.checked_mul(plan.bytes_per_pixel))
            .ok_or_else(|| "rotated staging buffer size overflow".to_owned())?;
        let staging_buffer = Buffer::allocate(device, logical_bytes, ResourceOptions::private(), None)?;
        Ok(Self {
            surface_buffer,
            staging_buffer,
            plan,
        })
    }

    fn dispatch_kernel(
        &self,
        cb: &rt::CommandBuffer,
        device: &rt::Device,
        dir: u32,
    ) -> Result<(), String> {
        let registry = crate::archive::Registry::for_device(device)?;
        let pipeline = registry.rotator.pipeline(device)?;
        let wpt = (self.plan.bytes_per_pixel / 4) as u32;
        let logical_stride = self
            .plan
            .logical_width
            .checked_mul(wpt)
            .ok_or_else(|| "rotated logical stride overflow".to_owned())?;
        let stored_stride = u32::try_from(self.plan.bytes_per_row / 4)
            .map_err(|_| "rotated stored stride exceeds u32".to_owned())?;
        let plane_off = u32::try_from(self.plan.offset / 4)
            .map_err(|_| "rotated plane offset exceeds u32".to_owned())?;
        let params: [u32; 8] = [
            self.plan.logical_width,
            self.plan.logical_height,
            logical_stride,
            stored_stride,
            u32::from(self.plan.rotation),
            dir,
            wpt,
            plane_off,
        ];
        let mut param_bytes = [0u8; 32];
        for (i, word) in params.iter().enumerate() {
            param_bytes[i * 4..(i + 1) * 4].copy_from_slice(&word.to_le_bytes());
        }
        let mut enc = cb
            .compute_command_encoder(rt::DispatchType::Serial)
            .map_err(|e| format!("rotate compute encoder: {e:?}"))?;
        enc.set_compute_pipeline_state(&pipeline)
            .map_err(|e| format!("rotate set pipeline: {e:?}"))?;
        if dir == 0 {
            enc.set_buffer(Some(&self.staging_buffer), 0, 0)
                .map_err(|e| format!("rotate set src: {e:?}"))?;
            enc.set_buffer(Some(&self.surface_buffer), 0, 1)
                .map_err(|e| format!("rotate set dst: {e:?}"))?;
        } else {
            enc.set_buffer(Some(&self.surface_buffer), 0, 0)
                .map_err(|e| format!("rotate set src: {e:?}"))?;
            enc.set_buffer(Some(&self.staging_buffer), 0, 1)
                .map_err(|e| format!("rotate set dst: {e:?}"))?;
        }
        enc.set_bytes(&param_bytes, 2)
            .map_err(|e| format!("rotate set params: {e:?}"))?;
        enc.dispatch_threads(
            [self.plan.logical_width, self.plan.logical_height, 1],
            [16, 16, 1],
        )
        .map_err(|e| format!("rotate dispatch: {e:?}"))?;
        enc.end_encoding();
        Ok(())
    }

    /// Before a render pass with `LoadAction::Load`: rotate IOSurface plane -> staging -> twin.
    pub fn encode_load(
        &self,
        cb: &rt::CommandBuffer,
        device: &rt::Device,
        twin: &rt::Texture,
    ) -> Result<(), String> {
        self.dispatch_kernel(cb, device, 1)?;
        let row_bytes = u64::from(self.plan.logical_width) * self.plan.bytes_per_pixel;
        let mut blit = cb
            .blit_command_encoder()
            .map_err(|e| format!("rotate load blit encoder: {e:?}"))?;
        blit.copy_from_buffer(
            &self.staging_buffer,
            rt::BufferLayout {
                offset: 0,
                bytes_per_row: row_bytes,
                bytes_per_image: 0,
            },
            [self.plan.logical_width, self.plan.logical_height, 1],
            twin,
            rt::TexturePlace {
                slice: 0,
                level: 0,
                origin: [0, 0, 0],
            },
        )
        .map_err(|e| format!("rotate load blit: {e:?}"))?;
        blit.end_encoding();
        Ok(())
    }

    /// After a render pass with `StoreAction::Store`: copy twin -> staging, then rotate into IOSurface.
    pub fn encode_store(
        &self,
        cb: &rt::CommandBuffer,
        device: &rt::Device,
        twin: &rt::Texture,
    ) -> Result<(), String> {
        let row_bytes = u64::from(self.plan.logical_width) * self.plan.bytes_per_pixel;
        let mut blit = cb
            .blit_command_encoder()
            .map_err(|e| format!("rotate store blit encoder: {e:?}"))?;
        blit.copy_from_texture_to_buffer(
            twin,
            rt::TexturePlace {
                slice: 0,
                level: 0,
                origin: [0, 0, 0],
            },
            [self.plan.logical_width, self.plan.logical_height, 1],
            &self.staging_buffer,
            rt::BufferLayout {
                offset: 0,
                bytes_per_row: row_bytes,
                bytes_per_image: 0,
            },
        )
        .map_err(|e| format!("rotate store blit: {e:?}"))?;
        blit.end_encoding();
        self.dispatch_kernel(cb, device, 0)?;
        Ok(())
    }
}

/// Pending post-render-pass rotation to emit when the render encoder ends.
pub struct PendingRotate {
    pub surface: Arc<RotatedSurface>,
    pub twin: rt::Texture,
}

#[cfg(test)]
mod tests {
    use super::*;

    fn landscape_fb(rotation: u64) -> TextureDescriptor {
        let mut d = TextureDescriptor::texture_2d(PixelFormat::BGRA8Unorm, 2688, 1216, false);
        d.framebuffer_only = true;
        d.rotation = rotation;
        d.usage = metal2vulkan::metal::TextureUsage::RENDER_TARGET;
        d
    }

    #[test]
    fn ios_quartzcore_rotated_framebuffer_pitch_validated_against_stored_extent() {
        let portrait_bpr: u64 = 1216 * 4; // 4864
        let alloc_len: u64 = portrait_bpr * 2688; // 13,074,432

        // Non-iOS policy keeps pre-rotation pitch rejection semantics.
        assert!(plan_rotated_surface(&landscape_fb(3), 0, portrait_bpr, alloc_len, false).is_err());

        // iOS policy accepts quarter-turn rotations (1, 3, 4) over the 1216x2688 portrait plane.
        for rot in [1u64, 3, 4] {
            let plan = plan_rotated_surface(&landscape_fb(rot), 0, portrait_bpr, alloc_len, true)
                .expect("iOS quarter-turn framebuffer over 1216x2688 IOSurface must be accepted");
            assert_eq!(plan.rotation, rot as u8);
            assert_eq!(plan.logical_width, 2688);
            assert_eq!(plan.logical_height, 1216);
            assert_eq!(plan.stored_width, 1216);
            assert_eq!(plan.stored_height, 2688);
            assert_eq!(plan.stored_end, alloc_len);
            assert!(plan.row_pitch_short);
        }

        // 180-degree rotation (2) stores 2688x1216 (row = 10752 > 4864) -> still refused!
        assert!(plan_rotated_surface(&landscape_fb(2), 0, portrait_bpr, alloc_len, true).is_err());

        // Stored pitch below 1216*4 (4848 < 4864) -> refused!
        assert!(plan_rotated_surface(&landscape_fb(3), 0, 4848, alloc_len, true).is_err());

        // Pitch not a multiple of 16 -> refused!
        assert!(plan_rotated_surface(&landscape_fb(3), 0, 4868, alloc_len, true).is_err());

        // Buffer shorter than stored 1216x2688 frame -> refused!
        assert!(plan_rotated_surface(&landscape_fb(3), 0, portrait_bpr, alloc_len - 4096, true).is_err());

        // Non-framebufferOnly -> refused!
        let mut non_fb = landscape_fb(3);
        non_fb.framebuffer_only = false;
        assert!(plan_rotated_surface(&non_fb, 0, portrait_bpr, alloc_len, true).is_err());

        // Rotation > 4 -> refused!
        assert!(plan_rotated_surface(&landscape_fb(5), 0, portrait_bpr, alloc_len, true).is_err());
    }

    #[test]
    fn rotate_surface_air_translates_to_valid_spirv() {
        let lib = Library::from_air(ROTATE_SURFACE_AIR)
            .expect("rotate_surface.air must decode as valid AIR");
        let names = lib.function_names();
        assert!(names.iter().any(|n| n == "rotate_surface"), "functions={names:?}");
        let func = lib.new_function_with_name("rotate_surface").unwrap();
        let profile_path = std::path::Path::new(env!("CARGO_MANIFEST_DIR"))
            .join("../metal2vulkan/crates/metal2vulkan-validation/profiles/runtime-floor.json");
        let json = std::fs::read_to_string(&profile_path)
            .unwrap_or_else(|e| panic!("read {}: {e}", profile_path.display()));
        let desc_vk = metal2vulkan::device::DeviceDescription::from_khronos_json(&json, None)
            .expect("runtime-floor profile parses");
        let dev = metal2vulkan::device::Device::from_queries(
            desc_vk,
            metal2vulkan::device::DevicePolicy::default(),
        )
        .expect("runtime-floor device derives");
        let desc = ComputePipelineDescriptor::new(StageSource::Function(func.function_descriptor()));
        let compiled = dev
            .compile_compute_pipeline(&desc, &metal2vulkan::Budget::default())
            .expect("rotate_surface must translate cleanly to SPIR-V");
        assert!(!compiled.stage.spirv.is_empty());
    }
}
