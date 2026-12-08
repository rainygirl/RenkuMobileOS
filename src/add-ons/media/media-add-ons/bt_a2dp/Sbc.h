/*
 * RenkuMobileOS: SBC encoder (A2DP specification, appendix B).
 * Distributed under the terms of the MIT License.
 */
#ifndef BT_A2DP_SBC_H
#define BT_A2DP_SBC_H


#include <SupportDefs.h>


enum sbc_channel_mode {
	SBC_MONO = 0,
	SBC_DUAL_CHANNEL = 1,
	SBC_STEREO = 2,
	SBC_JOINT_STEREO = 3
};


struct sbc_config {
	uint32	frequency;		// 16000, 32000, 44100 or 48000
	uint8	blocks;			// 4, 8, 12 or 16
	uint8	subbands;		// 4 or 8
	uint8	channelMode;	// sbc_channel_mode
	bool	snr;			// allocation method: SNR, else loudness
	uint8	bitpool;
};


class SbcEncoder {
public:
								SbcEncoder();

			status_t			Init(const sbc_config& config);

			int32				Channels() const { return fChannels; }
			// PCM frames (per channel) that make up one SBC frame
			int32				SamplesPerFrame() const
									{ return fConfig.blocks
										* fConfig.subbands; }
			// bytes of one encoded frame
			size_t				FrameLength() const;

			// encodes SamplesPerFrame() interleaved 16 bit samples per
			// channel into one frame; returns its length
			size_t				Encode(const int16* pcm, uint8* out);

private:
			void				_Analyze(int32 channel, const int16* pcm,
									float out[16][8]);
			void				_Allocate(const int8 scaleFactors[2][8],
									int8 bits[2][8]) const;

			sbc_config			fConfig;
			int32				fChannels;
			int32				fFrequencyIndex;
			float				fHistory[2][80];
			float				fMatrix[8][16];
			const float*		fProto;
};


#endif	// BT_A2DP_SBC_H
