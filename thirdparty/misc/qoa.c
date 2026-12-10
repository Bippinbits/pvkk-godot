#define QOA_IMPLEMENTATION
#define QOA_NO_STDIO

#include "qoa.h"

/* Godot (pathogenic fork): qoa_decode_frame in steps, so a playback decodes the slices it
reaches instead of a whole frame (5120 samples per channel) when it starts. */

/* Reads the frame header and the LMS state. Returns the read position of the first slice,
0 on a bad frame. */
unsigned int qoa_decode_frame_begin(const unsigned char *bytes, unsigned int size, qoa_desc *qoa, unsigned int *frame_samples) {
	unsigned int p = 0;
	*frame_samples = 0;
	if (size < 8 + QOA_LMS_LEN * 4 * qoa->channels) {
		return 0;
	}
	qoa_uint64_t frame_header = qoa_read_u64(bytes, &p);
	unsigned int channels   = (frame_header >> 56) & 0x0000ff;
	unsigned int samplerate = (frame_header >> 32) & 0xffffff;
	unsigned int samples    = (frame_header >> 16) & 0x00ffff;
	unsigned int frame_size = (frame_header      ) & 0x00ffff;
	unsigned int data_size = frame_size - 8 - QOA_LMS_LEN * 4 * channels;
	unsigned int num_slices = data_size / 8;
	unsigned int max_total_samples = num_slices * QOA_SLICE_LEN;
	if (
		channels != qoa->channels ||
		samplerate != qoa->samplerate ||
		frame_size > size ||
		samples * channels > max_total_samples
	) {
		return 0;
	}
	for (unsigned int c = 0; c < channels; c++) {
		qoa_uint64_t history = qoa_read_u64(bytes, &p);
		qoa_uint64_t weights = qoa_read_u64(bytes, &p);
		for (int i = 0; i < QOA_LMS_LEN; i++) {
			qoa->lms[c].history[i] = ((signed short)(history >> 48));
			history <<= 16;
			qoa->lms[c].weights[i] = ((signed short)(weights >> 48));
			weights <<= 16;
		}
	}
	*frame_samples = samples;
	return p;
}

/* Decodes the slices from read position p, *decoded samples per channel in, until more than
until samples per channel are decoded or the frame ends. Returns the new read position. */
unsigned int qoa_decode_frame_slices(const unsigned char *bytes, unsigned int p, qoa_desc *qoa, short *sample_data,
		unsigned int frame_samples, unsigned int *decoded, unsigned int until) {
	unsigned int channels = qoa->channels;
	unsigned int sample_index = *decoded;
	for (; sample_index < frame_samples && sample_index <= until; sample_index += QOA_SLICE_LEN) {
		for (unsigned int c = 0; c < channels; c++) {
			qoa_uint64_t slice = qoa_read_u64(bytes, &p);

			int scalefactor = (slice >> 60) & 0xf;
			slice <<= 4;

			int slice_start = sample_index * channels + c;
			int slice_end = qoa_clamp(sample_index + QOA_SLICE_LEN, 0, frame_samples) * channels + c;

			for (int si = slice_start; si < slice_end; si += channels) {
				int predicted = qoa_lms_predict(&qoa->lms[c]);
				int quantized = (slice >> 61) & 0x7;
				int dequantized = qoa_dequant_tab[scalefactor][quantized];
				int reconstructed = qoa_clamp_s16(predicted + dequantized);

				sample_data[si] = reconstructed;
				slice <<= 3;

				qoa_lms_update(&qoa->lms[c], reconstructed, dequantized);
			}
		}
	}
	*decoded = sample_index < frame_samples ? sample_index : frame_samples;
	return p;
}
