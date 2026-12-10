/**
 * The MIT License (MIT)
 * Copyright (c) 2026 Advanced Micro Devices, Inc. All rights reserved.
 *
 * Free-running (ap_ctrl_none, 512-bit AXI4-Stream) loopback and frame-transform
 * kernel for verifying the compute-shell p2p_mbox bidirectional P2P subsystem.
 *
 * Supports two deterministic packet modes (selected per TLAST-delimited packet):
 *   1. Framed Digest & Resize Mode (Beat 0[63:0] == "P2PMBOX1"):
 *      - Beat 0[63:0]    : 0x5032504D424F5831 ("P2PMBOX1")
 *      - Beat 0[79:64]   : out_beats (number of 512-bit RX beats to emit)
 *      - Beat 0[191:128] : 64-bit per-request seed / seq_id
 *      Absorbs all incoming TX beats at II=1 into a 512-bit rolling ROTL7-XOR
 *      digest (verifying every byte streamed from URAM), then emits `out_beats`
 *      512-bit beats at II=1 with TLAST=1 on beat `out_beats - 1`.
 *   2. Raw 1:1 Cut-Through Streaming Mode (any other Beat 0):
 *      Streams every incoming 512-bit beat directly out at II=1 with each
 *      64-bit lane XORed with 0xA5A55A5AF0F00F0F, preserving TLAST.
 */

#include <ap_axi_sdata.h>
#include <ap_int.h>
#include <hls_stream.h>

using axis512_t = ap_axiu<512, 0, 0, 0>;

static inline ap_uint<64> rotl64_7(ap_uint<64> x) {
#pragma HLS INLINE
    return (x << 7) | (x >> 57);
}

void p2p_mbox_loopback(hls::stream<axis512_t>& in_s, hls::stream<axis512_t>& out_s) {
#pragma HLS INTERFACE axis port = in_s
#pragma HLS INTERFACE axis port = out_s
#pragma HLS INTERFACE ap_ctrl_none port = return

    const ap_uint<64> kFrameMagic = 0x5032504D424F5831ULL; // "P2PMBOX1"
    const ap_uint<64> kFrameMix   = 0x5A5AA5A5C3C33C3CULL;
    const ap_uint<64> kRawXorMask = 0xA5A55A5AF0F00F0FULL;

    axis512_t first = in_s.read();
    ap_uint<64> magic = first.data(63, 0);

    if (magic == kFrameMagic) {
        ap_uint<16> out_beats = first.data(79, 64);
        if (out_beats == 0) {
            out_beats = 1;
        }
        ap_uint<64> seed = first.data(191, 128);
        ap_uint<512> acc = first.data;
        bool done = (first.last != 0);

    absorb_loop:
        while (!done) {
#pragma HLS PIPELINE II = 1
            axis512_t p = in_s.read();
            for (int k = 0; k < 8; ++k) {
#pragma HLS UNROLL
                ap_uint<64> prev_lane = acc(64 * k + 63, 64 * k);
                ap_uint<64> cur_lane  = p.data(64 * k + 63, 64 * k);
                acc(64 * k + 63, 64 * k) = rotl64_7(prev_lane) ^ cur_lane;
            }
            done = (p.last != 0);
        }

    emit_loop:
        for (ap_uint<16> j = 0; j < out_beats; ++j) {
#pragma HLS PIPELINE II = 1
            axis512_t out_p;
            out_p.keep = -1;
            out_p.strb = -1;
            out_p.last = (j + 1 == out_beats) ? 1 : 0;
            for (int k = 0; k < 8; ++k) {
#pragma HLS UNROLL
                ap_uint<64> acc_lane = acc(64 * k + 63, 64 * k);
                ap_uint<64> tag = seed + (ap_uint<64>(j) << 8) + ap_uint<64>(k);
                out_p.data(64 * k + 63, 64 * k) = acc_lane ^ tag ^ kFrameMix;
            }
            out_s.write(out_p);
        }
    } else {
        axis512_t out_first;
        out_first.keep = -1;
        out_first.strb = -1;
        out_first.last = first.last;
        for (int k = 0; k < 8; ++k) {
#pragma HLS UNROLL
            out_first.data(64 * k + 63, 64 * k) =
                first.data(64 * k + 63, 64 * k) ^ kRawXorMask;
        }
        out_s.write(out_first);

        bool done = (first.last != 0);
    raw_stream_loop:
        while (!done) {
#pragma HLS PIPELINE II = 1
            axis512_t p = in_s.read();
            axis512_t out_p;
            out_p.keep = -1;
            out_p.strb = -1;
            out_p.last = p.last;
            for (int k = 0; k < 8; ++k) {
#pragma HLS UNROLL
                out_p.data(64 * k + 63, 64 * k) =
                    p.data(64 * k + 63, 64 * k) ^ kRawXorMask;
            }
            out_s.write(out_p);
            done = (p.last != 0);
        }
    }
}
