// Copyright (c) 2026 Flexser Contributors. SPDX-License-Identifier: MIT
#pragma once

// ============================================================================
// core/binary_stream.hpp — Binary Chunk, Virtual Bitstream & Media Core Plane
// ----------------------------------------------------------------------------
// Interface Contract:
//   - Hidden decisions:
//       1. Discontiguous chunked bit reservoirs (`VirtualChunkBitReader`, both
//          LSB-first for Deflate and MSB-first for FLAC) clamp contiguous 64-bit
//          refills strictly to the active chunk slice (`cur_end - cur_ptr >= 8`),
//          preventing cross-chunk overreads into framing/CRC headers (B7/T20).
//       2. Shift-safe bit extraction (`0 <= n <= 32`, `0 <= count <= 64`, T15),
//          4-byte SMF 1.0 VLQ overflow firewall (`<= 0x0FFFFFFF`, T16), branchless
//          Rice ZigZag signed bijection (T17), and 33-bit-safe `int64_t` Mid-Side
//          stereo decorrelation (T18) share single authorities here.
//       3. Heavy codecs (CRC32, SIMD Adler32, CRC8/16, MD5, RFC 1950/1951 Zlib/
//          Deflate, Highway SIMD PNG scanline filters, FLAC Fixed/LPC predictors,
//          MIDI Running-Status state machine) compile once in `binary_runtime.cpp`
//          and emit directly into UniversalSink (`ValidateSink`, `TapeSink` with
//          zero-bloat `NodeKind::Bytes`, and `DirectSink<T>`).
//   - Caller obligations: Format headers (`midi.hpp`, `png.hpp`, `flac.hpp`) bind
//     `kStripUtf8Bom = false` so binary magic bytes are never stripped (B6).
//   - Failure semantics: Truncated chunks, CRC/Adler32/MD5 mismatches, invalid
//     Huffman trees, or malformed predictors fail deterministically with Error.
// ============================================================================

#include "byte_sink.hpp"
#include "dialect.hpp"
#include "document.hpp"
#include "result.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace flexser::core::binary {

inline constexpr uint32_t MAX_SMF_VLQ_BYTES = 4u;
inline constexpr uint32_t MAX_SMF_VLQ_VALUE = 0x0FFFFFFFu;
inline constexpr size_t DEFLATE_PRIMARY_BITS = 9u;
inline constexpr size_t DEFLATE_MAX_BITS = 15u;
inline constexpr size_t DEFLATE_MAX_SYMS = 288u;
inline constexpr size_t DEFLATE_MAX_HUFF_TABLE = 4096u;

[[nodiscard]] constexpr uint32_t make_fourcc(char a, char b, char c, char d) noexcept {
    return (static_cast<uint32_t>(static_cast<uint8_t>(a)) << 24) |
           (static_cast<uint32_t>(static_cast<uint8_t>(b)) << 16) |
           (static_cast<uint32_t>(static_cast<uint8_t>(c)) << 8)  |
           static_cast<uint32_t>(static_cast<uint8_t>(d));
}

[[nodiscard]] FLEXSER_AINLINE uint16_t load_be16(const uint8_t* p) noexcept {
    return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | p[1]);
}
[[nodiscard]] FLEXSER_AINLINE uint32_t load_be24(const uint8_t* p) noexcept {
    return (static_cast<uint32_t>(p[0]) << 16) | (static_cast<uint32_t>(p[1]) << 8) | p[2];
}
[[nodiscard]] FLEXSER_AINLINE uint32_t load_be32(const uint8_t* p) noexcept {
    uint32_t v = 0;
    std::memcpy(&v, p, 4u);
    return (std::endian::native == std::endian::little) ? flexser::detail::bswap32(v) : v;
}
inline void put_be16(flexser::detail::ByteSink& s, uint16_t v) {
    const char b[2] = {static_cast<char>((v >> 8) & 0xFFu), static_cast<char>(v & 0xFFu)};
    s.put_raw(b, 2u);
}
inline void put_be24(flexser::detail::ByteSink& s, uint32_t v) {
    const char b[3] = {static_cast<char>((v >> 16) & 0xFFu), static_cast<char>((v >> 8) & 0xFFu), static_cast<char>(v & 0xFFu)};
    s.put_raw(b, 3u);
}
inline void put_be32(flexser::detail::ByteSink& s, uint32_t v) {
    const char b[4] = {static_cast<char>((v >> 24) & 0xFFu), static_cast<char>((v >> 16) & 0xFFu),
                       static_cast<char>((v >> 8) & 0xFFu), static_cast<char>(v & 0xFFu)};
    s.put_raw(b, 4u);
}

// T17: Total 32-bit signed <-> unsigned ZigZag bijection for Rice residuals.
[[nodiscard]] constexpr uint32_t encode_rice_zigzag(int32_t v) noexcept {
    const auto u = static_cast<uint32_t>(v);
    const uint32_t sign_mask = uint32_t{0} - (u >> 31);
    return (u << 1) ^ sign_mask;
}
[[nodiscard]] constexpr int32_t decode_rice_zigzag(uint32_t u) noexcept {
    return static_cast<int32_t>((u >> 1) ^ (uint32_t{0} - (u & 1u)));
}

// T18: 33-bit-safe Mid-Side stereo decorrelation & exact integer reconstruction.
constexpr void encode_mid_side_i64(int32_t left, int32_t right, int64_t& out_mid, int64_t& out_side) noexcept {
    const int64_t l = left;
    const int64_t r = right;
    out_mid = (l + r) >> 1;
    out_side = l - r;
}
constexpr void decode_mid_side_i64(int64_t mid, int64_t side, int32_t& out_left, int32_t& out_right) noexcept {
    const int64_t m2 = (mid * 2LL) + (side & 1LL);
    out_left = static_cast<int32_t>((m2 + side) >> 1);
    out_right = static_cast<int32_t>((m2 - side) >> 1);
}

// T16: 4-byte SMF 1.0 7-bit Big-Endian VLQ reader/writer with overflow firewall.
[[nodiscard]] FLEXSER_AINLINE bool read_vlq_u32(
    const uint8_t*& p, const uint8_t* end, uint32_t& out) noexcept {
    uint32_t v = 0;
    for (uint32_t i = 0; i < MAX_SMF_VLQ_BYTES; ++i) {
        if (p >= end) [[unlikely]] return false;
        const uint8_t b = *p++;
        v = (v << 7) | static_cast<uint32_t>(b & 0x7Fu);
        if ((b & 0x80u) == 0u) {
            out = v;
            return true;
        }
    }
    return false;
}

inline void write_vlq_u32(flexser::detail::ByteSink& s, uint32_t v) {
    if (v > MAX_SMF_VLQ_VALUE) v = MAX_SMF_VLQ_VALUE;
    uint8_t buf[MAX_SMF_VLQ_BYTES];
    size_t n = 1u;
    buf[0] = static_cast<uint8_t>(v & 0x7Fu);
    v >>= 7;
    while (v > 0u && n < MAX_SMF_VLQ_BYTES) {
        buf[n++] = static_cast<uint8_t>((v & 0x7Fu) | 0x80u);
        v >>= 7;
    }
    while (n > 0u) s.put_char(static_cast<char>(buf[--n]));
}

struct ChunkSlice {
    const uint8_t* ptr = nullptr;
    size_t len = 0;
};

// T15 & B7/T20: Discontiguous chunk-clamped 64-bit bit-reservoir reader.
template <bool LsbFirst>
class VirtualChunkBitReader {
public:
    VirtualChunkBitReader() noexcept = default;
    explicit VirtualChunkBitReader(std::span<const ChunkSlice> slices) noexcept
        : slices_(slices) {
        advance_empty_slices();
    }
    VirtualChunkBitReader(const uint8_t* data, size_t len) noexcept
        : single_{data, len}, slices_(&single_, 1u) {
        advance_empty_slices();
    }

    [[nodiscard]] FLEXSER_AINLINE uint32_t bits_available_in_buf() const noexcept { return bit_cnt_; }
    [[nodiscard]] FLEXSER_AINLINE size_t total_bytes_consumed() const noexcept { return bytes_read_; }

    FLEXSER_AINLINE void refill() noexcept {
        if (bit_cnt_ > 56u) return;
        if (cur_ptr_ != nullptr && static_cast<size_t>(cur_end_ - cur_ptr_) >= 8u && bit_cnt_ == 0u) [[likely]] {
            uint64_t w = 0;
            std::memcpy(&w, cur_ptr_, 8u);
            if constexpr (LsbFirst) {
                if constexpr (std::endian::native == std::endian::big) w = flexser::detail::bswap64(w);
                bit_buf_ = w;
            } else {
                if constexpr (std::endian::native == std::endian::little) w = flexser::detail::bswap64(w);
                bit_buf_ = w;
            }
            cur_ptr_ += 8u;
            bytes_read_ += 8u;
            bit_cnt_ = 64u;
            return;
        }
        while (bit_cnt_ <= 56u) {
            if (cur_ptr_ >= cur_end_) {
                if (!next_nonempty_slice()) break;
            }
            const uint64_t b = *cur_ptr_++;
            ++bytes_read_;
            if constexpr (LsbFirst) {
                bit_buf_ |= (b << bit_cnt_);
            } else {
                bit_buf_ |= (b << (56u - bit_cnt_));
            }
            bit_cnt_ += 8u;
        }
    }

    // T15: Shift-safe peek/drop/read for 0 <= n <= 32.
    [[nodiscard]] FLEXSER_AINLINE bool ensure_bits(uint32_t n) noexcept {
        if (bit_cnt_ < n) refill();
        return bit_cnt_ >= n;
    }

    [[nodiscard]] FLEXSER_AINLINE uint32_t peek_bits(uint32_t n) const noexcept {
        if (n == 0u) return 0u;
        if constexpr (LsbFirst) {
            const uint64_t mask = (n == 32u) ? 0xFFFFFFFFULL : ((1ULL << n) - 1ULL);
            return static_cast<uint32_t>(bit_buf_ & mask);
        } else {
            return static_cast<uint32_t>(bit_buf_ >> (64u - n));
        }
    }

    FLEXSER_AINLINE void drop_bits(uint32_t n) noexcept {
        if (n == 0u) return;
        bit_cnt_ -= n;
        if (n == 64u) {
            bit_buf_ = 0ULL;
        } else if constexpr (LsbFirst) {
            bit_buf_ >>= n;
        } else {
            bit_buf_ <<= n;
        }
    }

    [[nodiscard]] FLEXSER_AINLINE bool read_bits(uint32_t n, uint32_t& out) noexcept {
        if (n == 0u) { out = 0u; return true; }
        if (!ensure_bits(n)) [[unlikely]] return false;
        out = peek_bits(n);
        drop_bits(n);
        return true;
    }

    [[nodiscard]] bool align_to_byte(bool require_zero_pad = false) noexcept {
        const uint32_t rem = bit_cnt_ & 7u;
        if (rem == 0u) return true;
        const uint32_t pad = peek_bits(rem);
        drop_bits(rem);
        return !require_zero_pad || (pad == 0u);
    }

    [[nodiscard]] bool read_aligned_bytes(uint8_t* dst, size_t n) noexcept {
        if ((bit_cnt_ & 7u) != 0u) return false;
        while (n > 0u && bit_cnt_ >= 8u) {
            *dst++ = static_cast<uint8_t>(peek_bits(8u));
            drop_bits(8u);
            --n;
        }
        while (n > 0u) {
            if (cur_ptr_ >= cur_end_ && !next_nonempty_slice()) return false;
            const size_t avail = static_cast<size_t>(cur_end_ - cur_ptr_);
            const size_t take = (n < avail) ? n : avail;
            std::memcpy(dst, cur_ptr_, take);
            cur_ptr_ += take;
            dst += take;
            bytes_read_ += take;
            n -= take;
        }
        return true;
    }

    [[nodiscard]] bool at_end() noexcept {
        if (bit_cnt_ > 0u) return false;
        if (cur_ptr_ < cur_end_) return false;
        return !next_nonempty_slice();
    }

private:
    void advance_empty_slices() noexcept {
        while (slice_idx_ < slices_.size() && slices_[slice_idx_].len == 0u) ++slice_idx_;
        if (slice_idx_ < slices_.size()) {
            cur_ptr_ = slices_[slice_idx_].ptr;
            cur_end_ = cur_ptr_ + slices_[slice_idx_].len;
            ++slice_idx_;
        }
    }
    [[nodiscard]] bool next_nonempty_slice() noexcept {
        while (slice_idx_ < slices_.size()) {
            const ChunkSlice s = slices_[slice_idx_++];
            if (s.len > 0u) {
                cur_ptr_ = s.ptr;
                cur_end_ = s.ptr + s.len;
                return true;
            }
        }
        cur_ptr_ = cur_end_ = nullptr;
        return false;
    }

    ChunkSlice single_{};
    std::span<const ChunkSlice> slices_{};
    size_t slice_idx_ = 0u;
    const uint8_t* cur_ptr_ = nullptr;
    const uint8_t* cur_end_ = nullptr;
    uint64_t bit_buf_ = 0ULL;
    uint32_t bit_cnt_ = 0u;
    size_t bytes_read_ = 0u;
};

template <bool LsbFirst>
class BitStreamWriter {
public:
    explicit BitStreamWriter(flexser::detail::ByteSink& sink) noexcept : sink_(sink) {}

    FLEXSER_AINLINE void write_bits(uint32_t val, uint32_t n) {
        if (n == 0u) return;
        const uint64_t mask = (n == 32u) ? 0xFFFFFFFFULL : ((1ULL << n) - 1ULL);
        const uint64_t v = static_cast<uint64_t>(val) & mask;
        if constexpr (LsbFirst) {
            bit_buf_ |= (v << bit_cnt_);
            bit_cnt_ += n;
            while (bit_cnt_ >= 8u) {
                sink_.put_char(static_cast<char>(bit_buf_ & 0xFFu));
                bit_buf_ >>= 8u;
                bit_cnt_ -= 8u;
            }
        } else {
            bit_buf_ = (bit_buf_ << n) | v;
            bit_cnt_ += n;
            while (bit_cnt_ >= 8u) {
                const uint32_t sh = bit_cnt_ - 8u;
                sink_.put_char(static_cast<char>((bit_buf_ >> sh) & 0xFFu));
                bit_cnt_ -= 8u;
                bit_buf_ &= (sh == 0u) ? 0ULL : ((1ULL << sh) - 1ULL);
            }
        }
    }

    void flush_zero_padded() {
        if (bit_cnt_ > 0u) {
            if constexpr (LsbFirst) {
                sink_.put_char(static_cast<char>(bit_buf_ & 0xFFu));
            } else {
                sink_.put_char(static_cast<char>((bit_buf_ << (8u - bit_cnt_)) & 0xFFu));
            }
            bit_buf_ = 0ULL;
            bit_cnt_ = 0u;
        }
    }

private:
    flexser::detail::ByteSink& sink_;
    uint64_t bit_buf_ = 0ULL;
    uint32_t bit_cnt_ = 0u;
};

// Checksum & compression primitives compiled in `src/core/binary_runtime.cpp`
[[nodiscard]] uint32_t crc32_ieee(const uint8_t* data, size_t len, uint32_t seed = 0u) noexcept;
[[nodiscard]] uint32_t adler32_simd(const uint8_t* data, size_t len, uint32_t seed = 1u) noexcept;
[[nodiscard]] uint8_t  crc8_flac(const uint8_t* data, size_t len, uint8_t seed = 0u) noexcept;
[[nodiscard]] uint16_t crc16_flac(const uint8_t* data, size_t len, uint16_t seed = 0u) noexcept;
void md5_128(const uint8_t* data, size_t len, uint8_t out16[16]) noexcept;

[[nodiscard]] bool zlib_decompress_chunks(
    std::span<const ChunkSlice> chunks, std::vector<uint8_t>& out, size_t max_out, Error& err);
void zlib_compress_bytes(std::span<const uint8_t> raw, flexser::detail::ByteSink& out);

// Canonical reflectable media models (usable directly with serde & UniversalSink)
struct MidiEvent {
    uint32_t delta_ticks = 0;
    uint8_t status = 0;
    uint8_t data1 = 0;
    uint8_t data2 = 0;
    std::vector<uint8_t> payload{};
    [[nodiscard]] bool operator==(const MidiEvent&) const = default;
};

struct MidiTrack {
    std::vector<MidiEvent> events{};
    [[nodiscard]] bool operator==(const MidiTrack&) const = default;
};

struct MidiFile {
    uint16_t format = 0;
    uint16_t num_tracks = 0;
    uint16_t division = 480;
    std::vector<MidiTrack> tracks{};
    [[nodiscard]] bool operator==(const MidiFile&) const = default;
};

struct PngTextEntry {
    std::string keyword{};
    std::string text{};
    [[nodiscard]] bool operator==(const PngTextEntry&) const = default;
};

struct PngImage {
    uint32_t width = 0;
    uint32_t height = 0;
    uint8_t bit_depth = 8;
    uint8_t color_type = 6;
    uint8_t interlace = 0;
    uint8_t channels = 4;
    uint32_t stride = 0;
    std::vector<uint8_t> palette{};
    std::vector<uint8_t> trns{};
    std::vector<PngTextEntry> texts{};
    std::vector<uint8_t> pixels{};
    [[nodiscard]] bool operator==(const PngImage&) const = default;
};

struct FlacAudio {
    uint32_t min_block_size = 4096;
    uint32_t max_block_size = 4096;
    uint32_t sample_rate = 44100;
    uint8_t channels = 2;
    uint8_t bits_per_sample = 16;
    uint64_t total_samples = 0;
    std::string vendor{};
    std::vector<std::string> comments{};
    std::vector<uint8_t> md5{};
    std::vector<uint8_t> pcm_s32le{};

    [[nodiscard]] std::span<const int32_t> samples_i32() const noexcept {
        return {reinterpret_cast<const int32_t*>(pcm_s32le.data()), pcm_s32le.size() / sizeof(int32_t)};
    }
    void set_samples_i32(std::span<const int32_t> s) {
        pcm_s32le.resize(s.size() * sizeof(int32_t));
        if (!s.empty()) std::memcpy(pcm_s32le.data(), s.data(), pcm_s32le.size());
        if (channels > 0u) total_samples = s.size() / channels;
    }
    [[nodiscard]] bool operator==(const FlacAudio&) const = default;
};

// UniversalSink projector: maps any reflectable media model into TapeSink (zero-bloat
// NodeKind::Bytes for byte vectors) or DirectSink<CustomUserStruct> from a single source.
template <typename ValT, typename SinkT>
[[nodiscard]] bool project_value_to_sink(const ValT& raw_v, SinkT& sink, Error& err) {
    const auto& v = serde::detail::unwrap_all(raw_v);
    using Clean = std::remove_cvref_t<decltype(v)>;
    if constexpr (std::same_as<Clean, bool>) {
        return sink.on_bool(v, 0u, err);
    } else if constexpr (std::is_unsigned_v<Clean>) {
        return sink.on_u64(static_cast<uint64_t>(v), 0u, err);
    } else if constexpr (std::is_signed_v<Clean> && std::is_integral_v<Clean>) {
        return sink.on_i64(static_cast<int64_t>(v), 0u, err);
    } else if constexpr (std::is_floating_point_v<Clean>) {
        return sink.on_f64(static_cast<double>(v), 0u, err);
    } else if constexpr (std::is_convertible_v<Clean, std::string_view>) {
        const std::string_view sv(v);
        return sink.on_string(dsl::StringToken{sv, dsl::StringOrigin::ScratchUnescaped, 0u}, err);
    } else if constexpr (reflect::is_byte_vector_v<Clean>) {
        const auto* bp = reinterpret_cast<const std::byte*>(v.data());
        return sink.on_bytes(dsl::BytesToken{std::span<const std::byte>(bp, v.size()),
                                             dsl::StringOrigin::ScratchUnescaped, 0u}, err);
    } else if constexpr (reflect::SequenceContainerLike<Clean>) {
        return sink.enter_array(v.size(), 0u, [&](auto& arr, Error& ae) -> bool {
            for (const auto& item : v) {
                if (!arr.next_element([&](auto& esink, Error& ee) {
                        return project_value_to_sink(item, esink, ee);
                    }, ae)) return false;
            }
            return true;
        }, err);
    } else if constexpr (reflect::ReflectableAggregate<Clean>) {
        constexpr size_t N = reflect::field_count_v<Clean>;
        return sink.enter_object(N, 0u, [&](auto& obj, Error& oe) -> bool {
            bool ok = true;
            reflect::for_each_field(v, [&](std::string_view fname, const auto& fval, auto) {
                if (!ok) return;
                const dsl::StringToken ktok{fname, dsl::StringOrigin::ScratchUnescaped, 0u};
                ok = obj.on_key(
                    ktok,
                    [&](auto& fsink, Error& fe) { return project_value_to_sink(fval, fsink, fe); },
                    [](Error&) { return true; },
                    oe);
            });
            return ok;
        }, err);
    } else {
        err = Error{ErrorCode::TypeMismatch, 0u, "unsupported field in binary model projection"};
        return false;
    }
}

template <Format Fmt, typename ModelT>
[[nodiscard]] Result<void> emit_model_into_dom(
    Document& doc, std::string_view raw_input, const ModelT& model, size_t init_nodes = 32u) {
    Error err{};
    TapeBuilder tb(doc, Fmt, raw_input.data(), raw_input.size(), init_nodes);
    dialect::TapeSinkState batch(tb, raw_input.data(), raw_input.size(), init_nodes);
    dialect::TapeValueSink sink(batch, 0u);
    if (!project_value_to_sink(model, sink, err)) return err;
    batch.emit.finish();
    return {};
}

// Compiled core codecs in `src/core/binary_runtime.cpp`
[[nodiscard]] Result<void> validate_midi_core(std::string_view input);
[[nodiscard]] Result<void> decode_midi_core(std::string_view input, MidiFile& out);
[[nodiscard]] Result<void> parse_midi_dom_core(Document& doc, std::string_view input);
void encode_midi_core(flexser::detail::ByteSink& sink, const MidiFile& midi);
void write_midi_dom_core(flexser::detail::ByteSink& sink, const Document& doc);

[[nodiscard]] Result<void> validate_png_core(std::string_view input);
[[nodiscard]] Result<void> decode_png_core(std::string_view input, PngImage& out);
[[nodiscard]] Result<void> parse_png_dom_core(Document& doc, std::string_view input);
void encode_png_core(flexser::detail::ByteSink& sink, const PngImage& img);
void write_png_dom_core(flexser::detail::ByteSink& sink, const Document& doc);

[[nodiscard]] Result<void> validate_flac_core(std::string_view input);
[[nodiscard]] Result<void> decode_flac_core(std::string_view input, FlacAudio& out);
[[nodiscard]] Result<void> parse_flac_dom_core(Document& doc, std::string_view input);
void encode_flac_core(flexser::detail::ByteSink& sink, const FlacAudio& audio);
void write_flac_dom_core(flexser::detail::ByteSink& sink, const Document& doc);

} // namespace flexser::core::binary
