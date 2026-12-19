/* SPDX-License-Identifier: GPL-3.0-or-later */
/*
 * jpeg_enc.h - a small baseline JPEG encoder for the recorder's MJPEG
 * video (src/host/rec_avi.c). Written for vslop from the JPEG standard
 * (ITU-T T.81: baseline sequential DCT, Huffman coding; Annex K's example
 * quantisation and Huffman tables); no code from other encoders.
 *
 * What it writes: one JFIF-less baseline JPEG per picture (SOI, DQT, SOF0,
 * DHT, SOS, EOI), YCbCr with 4:2:0 chroma, 8-bit, the standard Huffman
 * tables (no per-picture optimisation), quality 1..100 scaling the Annex K
 * tables the usual way (50 = the tables as printed). AVI's MJPEG readers
 * (ffmpeg, VLC, Windows' MJPEG decoder) take it as it is.
 * Not done: progressive or arithmetic coding, restart markers, other
 * subsamplings, greyscale.
 *
 * Input: w * h pixels, 0x00RRGGBB, any w, h from 1 to 65535 (edges are
 * repeated out to whole 16x16 blocks). Bounded: the output is at most
 * jpeg_max_size(w, h) bytes, so the caller's buffer never grows.
 */
#ifndef VSLOP_HOST_JPEG_ENC_H
#define VSLOP_HOST_JPEG_ENC_H
#include <stddef.h>
#include <stdint.h>

typedef struct JpegEnc JpegEnc;
/* Tables for a quality, scratch for a w x h picture. NULL = out of memory
 * or a size out of range. */
JpegEnc *jpeg_new(int w, int h, int quality);
void jpeg_free(JpegEnc *j);
/* The largest picture jpeg_encode() can make for w x h. */
size_t jpeg_max_size(int w, int h);
/* Encode px into out (jpeg_max_size() bytes): the length written. */
size_t jpeg_encode(JpegEnc *j, const uint32_t *px, uint8_t *out);

#endif /* VSLOP_HOST_JPEG_ENC_H */
