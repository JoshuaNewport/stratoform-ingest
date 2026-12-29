# .RDA (Radar Data Archive) File Format Specification

The `.RDA` format is a compressed, bitmask-optimized format for storing NEXRAD Level III radar data. The current format is in testing and thus may change

## File Structure

The entire file is compressed using **Gzip**.

Once decompressed, the file follows this structure:

| Offset | Size (bytes) | Description |
|--------|--------------|-------------|
| 0      | 4            | **Metadata Size (S)**: Little-endian 32-bit unsigned integer. |
| 4      | S            | **Metadata**: UTF-8 encoded JSON string. |
| 4 + S  | B            | **Bitmask**: Packed bitmask where each bit represents a data point. |
| 4 + S + B | V         | **Quantized Values**: Array of `b/8`-byte quantized values (8 or 16 bits) for "set" bits. |

### 1. Metadata (JSON)

The metadata block contains essential information about the radar frame or sweep.

**Key Map:**
- `s`: Station ID (e.g., "KTLX")
- `pc`: (Optional) Product code (written by the daemon).
- `p`: Product type or name (e.g., "digital_reflectivity", "super_res_velocity", "N0B", "spectrum_width", "differential_reflectivity", "correlation_coefficient").
- `t`: Timestamp (format: `YYYYMMDD_HHMMSS`).
- `e`: Elevation angle (tilt) in degrees (single-frame files).
- `f`: Format type (`"b"` for bitmask).
- `b`: Storage bit depth (`8` or `16`).
- `r`: Ray count (number of radials in the sweep).
- `g`: Gate count (number of range bins per ray).
- `gs`: Gate spacing (kilometers).
- `fg`: First gate distance (kilometers).
- `v`: Total number of valid (non-zero) data points.
- `qmin`: Minimum physical value mapped to quantized level 0.
- `qmax`: Maximum physical value mapped to quantized level 255 (or 65535 for 16-bit).
- `tilts`: (Optional) Array of tilt angles if the file contains a full volume.
- `rf`: (Optional) Length in bytes of the range-fold mask (section 4). Present only when the frame has range-folded bins.

### 2. Bitmask

The bitmask is a packed array of bits.
- **Total bits**: `ray_count * gate_count`
- **Total bytes (B)**: `ceil((ray_count * gate_count) / 8)`
- **Mapping**: Bit at index `i = (ray_idx * gate_count) + gate_idx` corresponds to the data point at `[ray_idx, gate_idx]`.
- **Bit Order**: Within a byte, bits are stored from Most Significant Bit (MSB) to Least Significant Bit (LSB). The bit at index 0 is `(byte[0] >> 7) & 1`.
- **Valid bits**: A bit is set only for valid data points (NEXRAD levels 2-255). Levels 0 (below SNR threshold) and 1 (range folded) are flags, not physical data, and are never stored here. Range-folded bins are recorded in the range-fold mask (section 4).

### 3. Quantized Values

Only the data points marked as `1` in the bitmask are stored in this array.
- **Total bytes (V)**: Equal to the number of `1` bits in the bitmask, multiplied by the value width (`b/8` bytes).
- **Data type**: `uint8` (0-255) for 8-bit storage, `uint16` (0-65535) for 16-bit storage.
- **De-quantization**:
  The raw value is mapped to a physical value using the `qmin`/`qmax` from the metadata when present:
  ```
  value = qmin + (raw / QUANT_MAX) * (qmax - qmin)
  ```
  where `QUANT_MAX` is `255.0` for 8-bit storage and `65535.0` for 16-bit storage.
  If `qmin`/`qmax` are absent, the per-product defaults below apply:
  - **Reflectivity**: `min = -33.0, max = 94.5`
  - **Velocity**: `min = -64.5, max = 63.0`
  - **Spectrum Width**: `min = 0.0, max = 64.0`
  - **Differential Reflectivity**: `min = -8.0, max = 8.0`
  - **Differential Phase**: `min = 0.0, max = 360.0`
  - **Correlation Coefficient**: `min = 0.0, max = 1.1`
  - **Dequantized Value**: `min + (uint8_val / 255.0) * (max - min)`

### 4. Range-fold mask (optional)

For products whose data level 1 means "range folded" (digital velocity 99/154, spectrum width 155, TDWR velocity 182, and dual-pol 159/161/163; see `level3/include/sci/l3/RangeFold.h`), a frame with at least one range-folded bin carries a second bitmask right after the quantized values.
- **Size**: the metadata key `rf` gives its length in bytes; it equals the main bitmask size B.
- **Layout**: same bit order and bin mapping as the main bitmask. A set bit means the bin was range folded: the radar saw an echo there but could not place it in range, so no value exists. It is not clear air.
- Frames without range-folded bins have neither the key nor the mask and are byte-identical to frames written before this section existed. Readers that ignore `rf` simply stop after the quantized values.

## Feature frames (`f: "v"`)

Products made of symbology or text rather than a ray/gate grid (storm tracks 58, hail index 59, TVS 61, mesocyclones 141, VAD Wind Profile 48; `IsFeatureProduct` in `ProductInfo.cpp`) are stored as `0.0.RDA` with `"f": "v"`. After gzip decompression:

| Offset | Size (bytes) | Description |
|--------|--------------|-------------|
| 0 | 4 | Metadata size S (u32, little-endian) |
| 4 | S | Metadata JSON: `s`, `pc`, `p`, `awips`, `t`, `e` (0), `f` (`"v"`), `lat`, `lon` |
| 4 + S | 4 | Payload size P (u32, little-endian) |
| 8 + S | P | Payload JSON |

The payload has `features` (symbology packets: `packet`, `kind`, `i`/`j` in 1/4 km counts east/north of the radar, `radius`, `points`, `attributes`, `text`) and `text_lines` (the product's graphic and tabular text).

### VAD Wind Profile (`p: "vad_wind_profile"`, product 48, AWIPS NVW)

One frame per volume, WSR-88D only. `features` is always empty (the product's symbology is the NWS time-height chart in screen coordinates, not map features). The payload adds `vad`, one object per row of the product's VAD table, in table order (ascending height):

| Key | Unit | Meaning |
|-----|------|---------|
| `h` | ft MSL | Height (table ALT x 100) |
| `u`, `v` | m/s | Wind components, toward east and toward north |
| `w` | cm/s | Vertical velocity from EVAD, or `null` (table `NA`) |
| `dir` | deg | Direction the wind blows from |
| `spd` | kt | Speed |
| `rms` | kt | RMS error of the VAD fit; higher is less reliable |
| `div` | 1e-3 / s | Divergence from EVAD, or `null` |
| `srng` | nm | Slant range of the fit |
| `elev` | deg | Elevation angle of the fit |

A height can appear twice (once from the VAD at a fixed height, once from EVAD). Both rows are kept; a reader drawing one barb per height should pick one, for example the lower `rms`. A volume with no usable winds has an empty `vad` array: that means no data, not calm.

## Accessing Data

To access data at a specific ray and gate index:
1. Decompress the file.
2. Read the 4-byte metadata size.
3. Parse the JSON metadata.
4. Calculate the bit index: `bit_idx = (ray_idx * gate_count) + gate_idx`.
5. Check if bit `bit_idx` is set in the bitmask.
6. If set, count the number of set bits from `0` to `bit_idx - 1`. Let this count be `k`.
7. The value is at `quantized_values[k]`.

## Rendering

A Python helper script `render_radar.py` is provided to decode and visualize `.RDA` files.

```bash
python render_radar.py path/to/file.RDA
```
