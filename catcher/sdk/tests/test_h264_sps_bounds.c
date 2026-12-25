// h264bitstream SPS 边界 harness。
//
// 本目标只编译 catcher/moonlight-qt/h264bitstream 的三个 C 源文件，不链接
// catcher.dll：这份 h264bitstream 只属于遗留 Qt 参考应用，交付的 catcher.dll
// 由 catcher/sdk 构建，不包含它。这里验证的是 fork 基线代码在 CVE-2026-41210
// （seq_parameter_set_id 越界写）与 v6.2.0 `3e24a7a1` 同批数组上界修复上的补丁。
//
// 判据：
//   · seq_parameter_set_id = 0 的正常 SPS 能解析，sps_table[0] 被更新。
//   · seq_parameter_set_id = 32 的畸形 SPS 被拒绝，且不得改写 sps_subset_table[0]
//     （旧代码会把 sps_table[32] 当成 sps_subset_table[0] 的指针并写穿它）。
//   · num_ref_frames_in_pic_order_cnt_cycle = 257 被钳到 256，不得写穿
//     offset_for_ref_frame[256]。
//   · cpb_cnt_minus1 = 32 被钳到 31，不得写穿 bit_rate_value_minus1[32] /
//     cpb_size_value_minus1[32] / cbr_flag[32]。
//   · 3 字节的截断 NAL 让 find_nal_unit() 返回 0，不得越界读。

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "h264_stream.h"

typedef struct {
    uint8_t data[128];
    size_t bitpos;
} bitwriter_t;

static void bw_put_bit(bitwriter_t* w, int bit)
{
    const size_t byte = w->bitpos / 8;
    const int shift = 7 - (int)(w->bitpos % 8);
    if (bit) {
        w->data[byte] |= (uint8_t)(1U << shift);
    }
    w->bitpos++;
}

static void bw_put_bits(bitwriter_t* w, uint32_t value, int count)
{
    int i;
    for (i = count - 1; i >= 0; --i) {
        bw_put_bit(w, (value >> i) & 1U);
    }
}

static void bw_put_ue(bitwriter_t* w, uint32_t value)
{
    const uint32_t code = value + 1U;
    int bits = 0;
    uint32_t t;
    for (t = code; t != 0; t >>= 1) {
        bits++;
    }
    for (int i = 1; i < bits; ++i) {
        bw_put_bit(w, 0);
    }
    bw_put_bits(w, code, bits);
}

static size_t bw_finish(bitwriter_t* w)
{
    while (w->bitpos % 8 != 0) {
        bw_put_bit(w, 0);
    }
    return w->bitpos / 8;
}

/* Emit one SPS NAL unit (header + RBSP with emulation-prevention bytes). */
static size_t finish_nal(uint8_t* out, size_t capacity, bitwriter_t* w)
{
    const size_t rbsp_size = bw_finish(w);
    if (rbsp_size + 2 > capacity) {
        return 0;
    }

    size_t j = 0;
    int zeros = 0;
    out[j++] = 0x67;  /* forbidden_zero_bit=0, nal_ref_idc=3, type=7 */
    for (size_t i = 0; i < rbsp_size; ++i) {
        const uint8_t b = w->data[i];
        if (zeros == 2 && b <= 3) {
            out[j++] = 0x03;
            zeros = 0;
        }
        out[j++] = b;
        if (b == 0) {
            zeros++;
        } else {
            zeros = 0;
        }
    }
    return j;
}

/* Build one SPS NAL unit (header + RBSP with emulation-prevention bytes). */
static size_t make_sps_nal(uint8_t* out, size_t capacity, uint32_t sps_id)
{
    bitwriter_t w;
    memset(&w, 0, sizeof(w));

    bw_put_bits(&w, 66, 8);   /* profile_idc: baseline */
    bw_put_bits(&w, 0, 8);    /* constraint flags + reserved */
    bw_put_bits(&w, 30, 8);   /* level_idc */
    bw_put_ue(&w, sps_id);
    bw_put_ue(&w, 0);         /* log2_max_frame_num_minus4 */
    bw_put_ue(&w, 0);         /* pic_order_cnt_type */
    bw_put_ue(&w, 0);         /* log2_max_pic_order_cnt_lsb_minus4 */
    bw_put_ue(&w, 1);         /* num_ref_frames */
    bw_put_bit(&w, 0);        /* gaps_in_frame_num_value_allowed_flag */
    bw_put_ue(&w, 1);         /* pic_width_in_mbs_minus1 */
    bw_put_ue(&w, 0);         /* pic_height_in_map_units_minus1 */
    bw_put_bit(&w, 1);        /* frame_mbs_only_flag */
    bw_put_bit(&w, 1);        /* direct_8x8_inference_flag */
    bw_put_bit(&w, 0);        /* frame_cropping_flag */
    bw_put_bit(&w, 0);        /* vui_parameters_present_flag */
    bw_put_bit(&w, 1);        /* rbsp_stop_one_bit */

    return finish_nal(out, capacity, &w);
}

/*
 * Build an SPS whose pic_order_cnt_type is 1 and whose
 * num_ref_frames_in_pic_order_cnt_cycle is declared_count, but which only
 * carries entry_count offset_for_ref_frame entries. The parser clamps the
 * declared value to 256, so entry_count=256 keeps the remaining fields aligned.
 */
static size_t make_sps_poc_cycle_nal(uint8_t* out, size_t capacity, uint32_t declared_count, uint32_t entry_count)
{
    bitwriter_t w;
    memset(&w, 0, sizeof(w));

    bw_put_bits(&w, 66, 8);   /* profile_idc: baseline */
    bw_put_bits(&w, 0, 8);    /* constraint flags + reserved */
    bw_put_bits(&w, 30, 8);   /* level_idc */
    bw_put_ue(&w, 0);         /* seq_parameter_set_id */
    bw_put_ue(&w, 0);         /* log2_max_frame_num_minus4 */
    bw_put_ue(&w, 1);         /* pic_order_cnt_type */
    bw_put_bit(&w, 0);        /* delta_pic_order_always_zero_flag */
    bw_put_ue(&w, 0);         /* offset_for_non_ref_pic (se 0) */
    bw_put_ue(&w, 0);         /* offset_for_top_to_bottom_field (se 0) */
    bw_put_ue(&w, declared_count);
    for (uint32_t i = 0; i < entry_count; ++i) {
        bw_put_ue(&w, 0);     /* offset_for_ref_frame[i] (se 0) */
    }
    bw_put_ue(&w, 1);         /* num_ref_frames */
    bw_put_bit(&w, 0);        /* gaps_in_frame_num_value_allowed_flag */
    bw_put_ue(&w, 1);         /* pic_width_in_mbs_minus1 */
    bw_put_ue(&w, 0);         /* pic_height_in_map_units_minus1 */
    bw_put_bit(&w, 1);        /* frame_mbs_only_flag */
    bw_put_bit(&w, 1);        /* direct_8x8_inference_flag */
    bw_put_bit(&w, 0);        /* frame_cropping_flag */
    bw_put_bit(&w, 0);        /* vui_parameters_present_flag */
    bw_put_bit(&w, 1);        /* rbsp_stop_one_bit */

    return finish_nal(out, capacity, &w);
}

/*
 * Build an SPS with VUI + nal_hrd_parameters whose cpb_cnt_minus1 is
 * declared_cpb, but which only carries entry_count HRD entries. The parser
 * clamps the declared value to 31, so entry_count=32 keeps the remaining
 * fields aligned.
 */
static size_t make_sps_hrd_nal(uint8_t* out, size_t capacity, uint32_t declared_cpb, uint32_t entry_count)
{
    bitwriter_t w;
    memset(&w, 0, sizeof(w));

    bw_put_bits(&w, 66, 8);   /* profile_idc: baseline */
    bw_put_bits(&w, 0, 8);    /* constraint flags + reserved */
    bw_put_bits(&w, 30, 8);   /* level_idc */
    bw_put_ue(&w, 0);         /* seq_parameter_set_id */
    bw_put_ue(&w, 0);         /* log2_max_frame_num_minus4 */
    bw_put_ue(&w, 0);         /* pic_order_cnt_type */
    bw_put_ue(&w, 0);         /* log2_max_pic_order_cnt_lsb_minus4 */
    bw_put_ue(&w, 1);         /* num_ref_frames */
    bw_put_bit(&w, 0);        /* gaps_in_frame_num_value_allowed_flag */
    bw_put_ue(&w, 1);         /* pic_width_in_mbs_minus1 */
    bw_put_ue(&w, 0);         /* pic_height_in_map_units_minus1 */
    bw_put_bit(&w, 1);        /* frame_mbs_only_flag */
    bw_put_bit(&w, 1);        /* direct_8x8_inference_flag */
    bw_put_bit(&w, 0);        /* frame_cropping_flag */
    bw_put_bit(&w, 1);        /* vui_parameters_present_flag */

    bw_put_bit(&w, 0);        /* aspect_ratio_info_present_flag */
    bw_put_bit(&w, 0);        /* overscan_info_present_flag */
    bw_put_bit(&w, 0);        /* video_signal_type_present_flag */
    bw_put_bit(&w, 0);        /* chroma_loc_info_present_flag */
    bw_put_bit(&w, 0);        /* timing_info_present_flag */
    bw_put_bit(&w, 1);        /* nal_hrd_parameters_present_flag */
    bw_put_ue(&w, declared_cpb);
    bw_put_bits(&w, 0, 4);    /* bit_rate_scale */
    bw_put_bits(&w, 0, 4);    /* cpb_size_scale */
    for (uint32_t i = 0; i < entry_count; ++i) {
        bw_put_ue(&w, 0);     /* bit_rate_value_minus1[i] */
        bw_put_ue(&w, 0);     /* cpb_size_value_minus1[i] */
        bw_put_bit(&w, 0);    /* cbr_flag[i] */
    }
    bw_put_bits(&w, 0, 5);    /* initial_cpb_removal_delay_length_minus1 */
    bw_put_bits(&w, 0, 5);    /* cpb_removal_delay_length_minus1 */
    bw_put_bits(&w, 0, 5);    /* dpb_output_delay_length_minus1 */
    bw_put_bits(&w, 0, 5);    /* time_offset_length */
    bw_put_bit(&w, 0);        /* vcl_hrd_parameters_present_flag */
    bw_put_bit(&w, 0);        /* low_delay_hrd_flag */
    bw_put_bit(&w, 0);        /* pic_struct_present_flag */
    bw_put_bit(&w, 0);        /* bitstream_restriction_flag */
    bw_put_bit(&w, 1);        /* rbsp_stop_one_bit */

    return finish_nal(out, capacity, &w);
}

static int check(int condition, const char* message)
{
    if (!condition) {
        fprintf(stderr, "FAIL: %s\n", message);
        return 0;
    }
    return 1;
}

int main(void)
{
    uint8_t nal[256];
    int failures = 0;

    h264_stream_t* h = h264_new();
    if (!h) {
        fprintf(stderr, "FAIL: h264_new() returned NULL\n");
        return 1;
    }

    size_t nal_size = make_sps_nal(nal, sizeof(nal), 0);
    failures += !check(nal_size > 0, "could not build SPS with seq_parameter_set_id=0");
    if (nal_size > 0) {
        const int result = read_nal_unit(h, nal, (int)nal_size);
        failures += !check(result >= 0, "valid SPS was rejected");
        failures += !check(h->sps->seq_parameter_set_id == 0, "valid SPS id was not parsed");
        failures += !check(h->sps_table[0]->profile_idc == 66, "sps_table[0] was not updated");
    }

    const sps_subset_t before = *h->sps_subset_table[0];

    nal_size = make_sps_nal(nal, sizeof(nal), 32);
    failures += !check(nal_size > 0, "could not build SPS with seq_parameter_set_id=32");
    if (nal_size > 0) {
        const int result = read_nal_unit(h, nal, (int)nal_size);
        failures += !check(result < 0, "malformed SPS with seq_parameter_set_id=32 was accepted");
        failures += !check(memcmp(&before, h->sps_subset_table[0], sizeof(before)) == 0,
                           "malformed SPS wrote through sps_subset_table[0]");
    }

    nal_size = make_sps_poc_cycle_nal(nal, sizeof(nal), 257, 256);
    failures += !check(nal_size > 0, "could not build SPS with 257 POC cycle entries");
    if (nal_size > 0) {
        const int result = read_nal_unit(h, nal, (int)nal_size);
        failures += !check(result >= 0, "SPS with 257 POC cycle entries was rejected");
        failures += !check(h->sps_table[0]->num_ref_frames_in_pic_order_cnt_cycle == 256,
                           "POC cycle count was not clamped to 256");
    }

    nal_size = make_sps_hrd_nal(nal, sizeof(nal), 32, 32);
    failures += !check(nal_size > 0, "could not build SPS with cpb_cnt_minus1=32");
    if (nal_size > 0) {
        const int result = read_nal_unit(h, nal, (int)nal_size);
        failures += !check(result >= 0, "SPS with cpb_cnt_minus1=32 was rejected");
        failures += !check(h->sps_table[0]->hrd_nal.cpb_cnt_minus1 == 31,
                           "HRD cpb_cnt_minus1 was not clamped to 31");
    }

    {
        uint8_t truncated[3] = {0x00, 0x00, 0x01};
        int nal_start = 0;
        int nal_end = 0;
        const int length = find_nal_unit(truncated, (int)sizeof(truncated), &nal_start, &nal_end);
        failures += !check(length == 0, "truncated NAL was not rejected");
    }

    h264_free(h);

    if (failures != 0) {
        fprintf(stderr, "%d h264bitstream SPS bound check(s) failed\n", failures);
        return 1;
    }
    printf("h264bitstream SPS bound checks passed\n");
    return 0;
}
