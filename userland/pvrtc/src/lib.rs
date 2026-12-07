use std::slice;

const RGB_4BPP: u32 = 0x8c00;
const RGB_2BPP: u32 = 0x8c01;
const RGBA_4BPP: u32 = 0x8c02;
const RGBA_2BPP: u32 = 0x8c03;

fn decode(format: u32, width: usize, height: usize, data: &[u8], pixels: &mut [u32]) -> bool {
    let (two_bpp, alpha) = match format {
        RGB_4BPP => (false, false),
        RGB_2BPP => (true, false),
        RGBA_4BPP => (false, true),
        RGBA_2BPP => (true, true),
        _ => return false,
    };
    if !width.is_power_of_two() || !height.is_power_of_two() {
        return false;
    }

    // PVRTC stores at least two words in each axis, even at the smallest mip levels.
    let padded_width = width.max(if two_bpp { 16 } else { 8 });
    let padded_height = height.max(8);
    let Some(padded_pixels) = padded_width.checked_mul(padded_height) else {
        return false;
    };
    let compressed_size = padded_pixels / if two_bpp { 4 } else { 2 };
    if data.len() != compressed_size || width.checked_mul(height) != Some(pixels.len()) {
        return false;
    }

    if padded_pixels == pixels.len() {
        if texture2ddecoder::decode_pvrtc(data, width, height, pixels, two_bpp).is_err() {
            return false;
        }
    } else {
        let mut padded = Vec::new();
        if padded.try_reserve_exact(padded_pixels).is_err() {
            return false;
        }
        padded.resize(padded_pixels, 0);
        if texture2ddecoder::decode_pvrtc(data, padded_width, padded_height, &mut padded, two_bpp)
            .is_err()
        {
            return false;
        }
        for (row, padded_row) in pixels
            .chunks_exact_mut(width)
            .zip(padded.chunks_exact(padded_width))
        {
            row.copy_from_slice(&padded_row[..width]);
        }
    }

    for pixel in pixels {
        let [blue, green, red, decoded_alpha] = pixel.to_le_bytes();
        *pixel = u32::from_ne_bytes([red, green, blue, if alpha { decoded_alpha } else { 255 }]);
    }
    true
}

/// Decodes a PVRTC1 image to tightly packed RGBA8.
///
/// # Safety
/// `data` must point to `data_len` readable bytes. `pixels` must point to
/// `width * height` initialized, writable u32 values disjoint from `data`.
#[no_mangle]
pub unsafe extern "C" fn redwood_decode_pvrtc1(
    format: u32,
    width: usize,
    height: usize,
    data: *const u8,
    data_len: usize,
    pixels: *mut u32,
) -> bool {
    let Some(count) = width.checked_mul(height) else {
        return false;
    };
    if data.is_null()
        || pixels.is_null()
        || data_len > isize::MAX as usize
        || count > isize::MAX as usize / size_of::<u32>()
    {
        return false;
    }
    // The caller supplies initialized, disjoint buffers for the duration of this call.
    let data = unsafe { slice::from_raw_parts(data, data_len) };
    let pixels = unsafe { slice::from_raw_parts_mut(pixels, count) };
    decode(format, width, height, data, pixels)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn decodes_rgb_and_rgba_at_both_bit_rates() {
        // Both PVRTC endpoints are opaque red in every word.
        let red = [0, 0, 0, 0, 0x00, 0xfc, 0x00, 0xfc].repeat(4);
        for (format, width) in [
            (RGB_4BPP, 8),
            (RGB_2BPP, 16),
            (RGBA_4BPP, 8),
            (RGBA_2BPP, 16),
        ] {
            let mut pixels = vec![0; width * 8];
            assert!(decode(format, width, 8, &red, &mut pixels));
            assert!(pixels
                .iter()
                .all(|pixel| pixel.to_ne_bytes() == [255, 0, 0, 255]));
        }
    }

    #[test]
    fn crops_padded_mips_and_preserves_rgba_alpha() {
        let transparent = [0; 32];
        let mut pixels = [0; 2];
        assert!(decode(RGB_2BPP, 2, 1, &transparent, &mut pixels));
        assert_eq!(pixels[0].to_ne_bytes(), [0, 0, 0, 255]);
        assert!(decode(RGBA_4BPP, 2, 1, &transparent, &mut pixels));
        assert_eq!(pixels, [0; 2]);
    }

    #[test]
    fn rejects_bad_sizes_and_formats() {
        let data = [0; 32];
        assert!(!decode(RGB_2BPP, 16, 8, &data[..31], &mut [0; 128]));
        assert!(!decode(RGB_4BPP, 7, 8, &data, &mut [0; 56]));
        assert!(!decode(RGBA_4BPP, 8, 8, &data, &mut [0; 63]));
        assert!(!decode(0, 8, 8, &data, &mut [0; 64]));
    }
}
