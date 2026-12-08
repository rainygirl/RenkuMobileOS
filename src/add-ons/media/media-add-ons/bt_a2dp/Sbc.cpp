/*
 * RenkuMobileOS: SBC encoder, written from the A2DP specification
 * (appendix B: analysis filter, scale factors, bit allocation,
 * quantization and frame syntax). Floating point, one frame at a time.
 * Distributed under the terms of the MIT License.
 */


#include "Sbc.h"

#include <math.h>
#include <string.h>


// prototype filters (A2DP specification, tables 12.23 and 12.24)
static const float kProto4[40] = {
	0.00000000E+00f, 5.36548976E-04f, 1.49188357E-03f, 2.73370904E-03f,
	3.83720193E-03f, 3.89205149E-03f, 1.86581691E-03f, -3.06012286E-03f,
	1.09137620E-02f, 2.04385087E-02f, 2.88757392E-02f, 3.21939290E-02f,
	2.58767811E-02f, 6.13245186E-03f, -2.88217274E-02f, -7.76463494E-02f,
	1.35593274E-01f, 1.94987841E-01f, 2.46636662E-01f, 2.81828203E-01f,
	2.94315332E-01f, 2.81828203E-01f, 2.46636662E-01f, 1.94987841E-01f,
	-1.35593274E-01f, -7.76463494E-02f, -2.88217274E-02f, 6.13245186E-03f,
	2.58767811E-02f, 3.21939290E-02f, 2.88757392E-02f, 2.04385087E-02f,
	-1.09137620E-02f, -3.06012286E-03f, 1.86581691E-03f, 3.89205149E-03f,
	3.83720193E-03f, 2.73370904E-03f, 1.49188357E-03f, 5.36548976E-04f
};

static const float kProto8[80] = {
	0.00000000E+00f, 1.56575398E-04f, 3.43256425E-04f, 5.54620202E-04f,
	8.23919506E-04f, 1.13992507E-03f, 1.47640169E-03f, 1.78371725E-03f,
	2.01182542E-03f, 2.10371989E-03f, 1.99454554E-03f, 1.61656283E-03f,
	9.02154502E-04f, -1.78805361E-04f, -1.64973098E-03f, -3.49717454E-03f,
	5.65949473E-03f, 8.02941163E-03f, 1.04584443E-02f, 1.27472335E-02f,
	1.46525263E-02f, 1.59045603E-02f, 1.62208471E-02f, 1.53184106E-02f,
	1.29371806E-02f, 8.85757540E-03f, 2.92408442E-03f, -4.91578024E-03f,
	-1.46404076E-02f, -2.61098752E-02f, -3.90751381E-02f, -5.31873032E-02f,
	6.79989431E-02f, 8.29847578E-02f, 9.75753918E-02f, 1.11196689E-01f,
	1.23264548E-01f, 1.33264415E-01f, 1.40753505E-01f, 1.45389847E-01f,
	1.46955068E-01f, 1.45389847E-01f, 1.40753505E-01f, 1.33264415E-01f,
	1.23264548E-01f, 1.11196689E-01f, 9.75753918E-02f, 8.29847578E-02f,
	-6.79989431E-02f, -5.31873032E-02f, -3.90751381E-02f, -2.61098752E-02f,
	-1.46404076E-02f, -4.91578024E-03f, 2.92408442E-03f, 8.85757540E-03f,
	1.29371806E-02f, 1.53184106E-02f, 1.62208471E-02f, 1.59045603E-02f,
	1.46525263E-02f, 1.27472335E-02f, 1.04584443E-02f, 8.02941163E-03f,
	-5.65949473E-03f, -3.49717454E-03f, -1.64973098E-03f, -1.78805361E-04f,
	9.02154502E-04f, 1.61656283E-03f, 1.99454554E-03f, 2.10371989E-03f,
	2.01182542E-03f, 1.78371725E-03f, 1.47640169E-03f, 1.13992507E-03f,
	8.23919506E-04f, 5.54620202E-04f, 3.43256425E-04f, 1.56575398E-04f
};

// loudness offsets (tables 12.21 and 12.22), by frequency index
static const int8 kOffset4[4][4] = {
	{ -1, 0, 0, 0 }, { -2, 0, 0, 1 }, { -2, 0, 0, 1 }, { -2, 0, 0, 1 }
};
static const int8 kOffset8[4][8] = {
	{ -2, 0, 0, 0, 0, 0, 0, 1 }, { -3, 0, 0, 0, 0, 0, 1, 2 },
	{ -4, 0, 0, 0, 0, 0, 1, 2 }, { -4, 0, 0, 0, 0, 0, 1, 2 }
};


class BitWriter {
public:
	BitWriter(uint8* buffer) : fBuffer(buffer), fBit(0) {}

	void Put(uint32 value, int32 bits)
	{
		for (int32 i = bits - 1; i >= 0; i--) {
			uint8& byte = fBuffer[fBit >> 3];
			if ((fBit & 7) == 0)
				byte = 0;
			if ((value >> i) & 1)
				byte |= 0x80 >> (fBit & 7);
			fBit++;
		}
	}

	size_t Bytes() const { return (fBit + 7) / 8; }

private:
	uint8*	fBuffer;
	size_t	fBit;
};


// CRC-8, x^8 + x^4 + x^3 + x^2 + 1, initial value 0x0f, MSB first
static uint8
crc8_bits(uint8 crc, uint32 value, int32 bits)
{
	for (int32 i = bits - 1; i >= 0; i--) {
		bool bit = ((value >> i) & 1) != 0;
		bool top = (crc & 0x80) != 0;
		crc <<= 1;
		if (bit != top)
			crc ^= 0x1d;
	}
	return crc;
}


SbcEncoder::SbcEncoder()
	:
	fChannels(0),
	fFrequencyIndex(0),
	fProto(NULL)
{
	memset(&fConfig, 0, sizeof(fConfig));
}


status_t
SbcEncoder::Init(const sbc_config& config)
{
	switch (config.frequency) {
		case 16000: fFrequencyIndex = 0; break;
		case 32000: fFrequencyIndex = 1; break;
		case 44100: fFrequencyIndex = 2; break;
		case 48000: fFrequencyIndex = 3; break;
		default: return B_BAD_VALUE;
	}
	if ((config.blocks != 4 && config.blocks != 8 && config.blocks != 12
			&& config.blocks != 16)
		|| (config.subbands != 4 && config.subbands != 8)
		|| config.channelMode > SBC_JOINT_STEREO)
		return B_BAD_VALUE;

	fConfig = config;
	fChannels = config.channelMode == SBC_MONO ? 1 : 2;
	int32 maxBitpool = (config.channelMode == SBC_MONO
		|| config.channelMode == SBC_DUAL_CHANNEL ? 16 : 32) * config.subbands;
	if (fConfig.bitpool > maxBitpool)
		fConfig.bitpool = maxBitpool;

	int32 m = config.subbands;
	fProto = m == 8 ? kProto8 : kProto4;
	for (int32 i = 0; i < m; i++) {
		for (int32 k = 0; k < 2 * m; k++)
			fMatrix[i][k] = cosf((i + 0.5f) * (k - m / 2) * M_PI / m);
	}
	memset(fHistory, 0, sizeof(fHistory));
	return B_OK;
}


size_t
SbcEncoder::FrameLength() const
{
	int32 m = fConfig.subbands;
	size_t bits = 4 * 8 + 4 * m * fChannels;
	if (fConfig.channelMode == SBC_MONO
		|| fConfig.channelMode == SBC_DUAL_CHANNEL)
		bits += fConfig.blocks * fChannels * fConfig.bitpool;
	else {
		bits += fConfig.blocks * fConfig.bitpool;
		if (fConfig.channelMode == SBC_JOINT_STEREO)
			bits += m;
	}
	return (bits + 7) / 8;
}


/*!	Polyphase analysis (figure 12.5) of one channel of interleaved PCM into
	blocks x subbands samples.
*/
void
SbcEncoder::_Analyze(int32 channel, const int16* pcm, float out[16][8])
{
	int32 m = fConfig.subbands;
	int32 length = 10 * m;
	float* x = fHistory[channel];

	for (int32 blk = 0; blk < fConfig.blocks; blk++) {
		memmove(x + m, x, (length - m) * sizeof(float));
		for (int32 i = m - 1; i >= 0; i--)
			x[i] = pcm[((blk * m) + (m - 1 - i)) * fChannels + channel];

		float y[16];
		for (int32 i = 0; i < 2 * m; i++) {
			float sum = 0;
			for (int32 k = 0; k < 5; k++)
				sum += fProto[i + k * 2 * m] * x[i + k * 2 * m];
			y[i] = sum;
		}
		for (int32 i = 0; i < m; i++) {
			float sum = 0;
			for (int32 k = 0; k < 2 * m; k++)
				sum += fMatrix[i][k] * y[k];
			out[blk][i] = sum;
		}
	}
}


/*!	Bit allocation (section 12.6.3), for the channels that share the bitpool:
	both for STEREO and JOINT_STEREO, each by itself otherwise.
*/
void
SbcEncoder::_Allocate(const int8 scaleFactors[2][8], int8 bits[2][8]) const
{
	int32 m = fConfig.subbands;
	bool shared = fConfig.channelMode == SBC_STEREO
		|| fConfig.channelMode == SBC_JOINT_STEREO;
	int32 groups = shared ? 1 : fChannels;
	int32 perGroup = shared ? 2 : 1;

	for (int32 group = 0; group < groups; group++) {
		int32 first = group;
		int32 bitneed[2][8];
		int32 maxBitneed = 0;
		for (int32 c = 0; c < perGroup; c++) {
			int32 ch = first + c;
			for (int32 sb = 0; sb < m; sb++) {
				int32 sf = scaleFactors[ch][sb];
				int32 need;
				if (fConfig.snr)
					need = sf;
				else if (sf == 0)
					need = -5;
				else {
					int32 loudness = sf - (m == 4
						? kOffset4[fFrequencyIndex][sb]
						: kOffset8[fFrequencyIndex][sb]);
					need = loudness > 0 ? loudness / 2 : loudness;
				}
				bitneed[c][sb] = need;
				if (need > maxBitneed)
					maxBitneed = need;
			}
		}

		int32 bitpool = fConfig.bitpool;
		int32 bitcount = 0;
		int32 slicecount = 0;
		int32 bitslice = maxBitneed + 1;
		do {
			bitslice--;
			bitcount += slicecount;
			slicecount = 0;
			for (int32 c = 0; c < perGroup; c++) {
				for (int32 sb = 0; sb < m; sb++) {
					if (bitneed[c][sb] > bitslice + 1
						&& bitneed[c][sb] < bitslice + 16)
						slicecount++;
					else if (bitneed[c][sb] == bitslice + 1)
						slicecount += 2;
				}
			}
		} while (bitcount + slicecount < bitpool);
		if (bitcount + slicecount == bitpool) {
			bitcount += slicecount;
			bitslice--;
		}

		int32 b[2][8];
		for (int32 c = 0; c < perGroup; c++) {
			for (int32 sb = 0; sb < m; sb++) {
				if (bitneed[c][sb] < bitslice + 2)
					b[c][sb] = 0;
				else {
					b[c][sb] = bitneed[c][sb] - bitslice;
					if (b[c][sb] > 16)
						b[c][sb] = 16;
				}
			}
		}

		int32 c = 0;
		int32 sb = 0;
		while (bitcount < bitpool && sb < m) {
			if (b[c][sb] >= 2 && b[c][sb] < 16) {
				b[c][sb]++;
				bitcount++;
			} else if (bitneed[c][sb] == bitslice + 1
				&& bitpool > bitcount + 1) {
				b[c][sb] = 2;
				bitcount += 2;
			}
			if (perGroup == 1 || c == 1) {
				c = 0;
				sb++;
			} else
				c = 1;
		}
		c = 0;
		sb = 0;
		while (bitcount < bitpool && sb < m) {
			if (b[c][sb] < 16) {
				b[c][sb]++;
				bitcount++;
			}
			if (perGroup == 1 || c == 1) {
				c = 0;
				sb++;
			} else
				c = 1;
		}

		for (int32 c2 = 0; c2 < perGroup; c2++) {
			for (int32 sb2 = 0; sb2 < m; sb2++)
				bits[first + c2][sb2] = b[c2][sb2];
		}
	}
}


static int8
scale_factor_for(float maxAbs)
{
	// the smallest scale factor with 2^(sf + 1) above the peak
	int8 sf = 0;
	while (sf < 15 && (float)(1 << (sf + 1)) <= maxAbs)
		sf++;
	return sf;
}


size_t
SbcEncoder::Encode(const int16* pcm, uint8* out)
{
	int32 m = fConfig.subbands;
	int32 blocks = fConfig.blocks;

	float samples[2][16][8];
	for (int32 ch = 0; ch < fChannels; ch++)
		_Analyze(ch, pcm, samples[ch]);

	// scale factors, joint stereo decision
	int8 scaleFactors[2][8];
	uint8 join = 0;
	for (int32 ch = 0; ch < fChannels; ch++) {
		for (int32 sb = 0; sb < m; sb++) {
			float peak = 0;
			for (int32 blk = 0; blk < blocks; blk++)
				peak = fmaxf(peak, fabsf(samples[ch][blk][sb]));
			scaleFactors[ch][sb] = scale_factor_for(peak);
		}
	}
	if (fConfig.channelMode == SBC_JOINT_STEREO) {
		for (int32 sb = 0; sb < m - 1; sb++) {
			float peakMid = 0, peakSide = 0;
			for (int32 blk = 0; blk < blocks; blk++) {
				float l = samples[0][blk][sb];
				float r = samples[1][blk][sb];
				peakMid = fmaxf(peakMid, fabsf((l + r) / 2));
				peakSide = fmaxf(peakSide, fabsf((l - r) / 2));
			}
			int8 sfMid = scale_factor_for(peakMid);
			int8 sfSide = scale_factor_for(peakSide);
			if (scaleFactors[0][sb] + scaleFactors[1][sb] > sfMid + sfSide) {
				join |= 1 << (m - 1 - sb);
				scaleFactors[0][sb] = sfMid;
				scaleFactors[1][sb] = sfSide;
				for (int32 blk = 0; blk < blocks; blk++) {
					float l = samples[0][blk][sb];
					float r = samples[1][blk][sb];
					samples[0][blk][sb] = (l + r) / 2;
					samples[1][blk][sb] = (l - r) / 2;
				}
			}
		}
	}

	int8 bits[2][8];
	_Allocate(scaleFactors, bits);

	// header
	static const uint8 kBlocksCode[17] = { 0, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0,
		2, 0, 0, 0, 3 };
	uint8 config = (fFrequencyIndex << 6) | (kBlocksCode[blocks] << 4)
		| (fConfig.channelMode << 2) | ((fConfig.snr ? 1 : 0) << 1)
		| (m == 8 ? 1 : 0);

	BitWriter writer(out);
	writer.Put(0x9c, 8);
	writer.Put(config, 8);
	writer.Put(fConfig.bitpool, 8);
	writer.Put(0, 8);	// CRC, below

	uint8 crc = 0x0f;
	crc = crc8_bits(crc, config, 8);
	crc = crc8_bits(crc, fConfig.bitpool, 8);
	if (fConfig.channelMode == SBC_JOINT_STEREO) {
		// join[0..m-2], then RFA (0)
		writer.Put(join, m);
		crc = crc8_bits(crc, join, m);
	}
	for (int32 ch = 0; ch < fChannels; ch++) {
		for (int32 sb = 0; sb < m; sb++) {
			writer.Put(scaleFactors[ch][sb], 4);
			crc = crc8_bits(crc, scaleFactors[ch][sb], 4);
		}
	}
	out[3] = crc;

	// quantized samples (section 12.7.5)
	for (int32 blk = 0; blk < blocks; blk++) {
		for (int32 ch = 0; ch < fChannels; ch++) {
			for (int32 sb = 0; sb < m; sb++) {
				int32 b = bits[ch][sb];
				if (b == 0)
					continue;
				uint32 levels = (1u << b) - 1;
				float scale = (float)(1 << (scaleFactors[ch][sb] + 1));
				float value = (samples[ch][blk][sb] / scale + 1.0f)
					* levels / 2.0f;
				int32 q = (int32)floorf(value);
				if (q < 0)
					q = 0;
				else if (q > (int32)levels - 1)
					q = levels - 1;
				writer.Put(q, b);
			}
		}
	}

	return writer.Bytes();
}
