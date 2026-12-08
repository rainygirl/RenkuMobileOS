/*
 * RenkuMobileOS: Bluetooth audio output node (A2DP source).
 * Distributed under the terms of the MIT License.
 */
#ifndef BT_A2DP_NODE_H
#define BT_A2DP_NODE_H


#include <BufferConsumer.h>
#include <MediaEventLooper.h>
#include <Locker.h>

#include "A2dpLink.h"
#include "Sbc.h"


class BtA2dpNode : public BBufferConsumer, public BMediaEventLooper {
public:
								BtA2dpNode(BMediaAddOn* addOn);

	static	int32				Instances() { return sInstances; }

	// BMediaNode
	virtual	BMediaAddOn*		AddOn(int32* internalID) const;
	virtual	status_t			HandleMessage(int32 message, const void* data,
									size_t size);

	// BBufferConsumer
	virtual	status_t			AcceptFormat(const media_destination& dest,
									media_format* format);
	virtual	status_t			GetNextInput(int32* cookie,
									media_input* input);
	virtual	void				DisposeInputCookie(int32 cookie);
	virtual	void				BufferReceived(BBuffer* buffer);
	virtual	void				ProducerDataStatus(
									const media_destination& forWhom,
									int32 status, bigtime_t atPerformanceTime);
	virtual	status_t			GetLatencyFor(const media_destination& forWhom,
									bigtime_t* latency,
									media_node_id* timeSource);
	virtual	status_t			Connected(const media_source& producer,
									const media_destination& where,
									const media_format& format,
									media_input* input);
	virtual	void				Disconnected(const media_source& producer,
									const media_destination& where);
	virtual	status_t			FormatChanged(const media_source& producer,
									const media_destination& consumer,
									int32 changeTag,
									const media_format& format);

protected:
	virtual						~BtA2dpNode();

	// BMediaEventLooper
	virtual	void				NodeRegistered();
	virtual	void				HandleEvent(const media_timed_event* event,
									bigtime_t lateness,
									bool realTimeEvent = false);

private:
	static	status_t			_StreamThread(void* self);
			void				_Stream();
			void				_StreamSession(A2dpLink& link);
			void				_DumpSession();
			bool				_TakeFrame(int16* pcm, size_t samples,
									int32 channels);
			void				_SetState(const char* state);
			void				_RouteMixer(bool toBluetooth);
			void				_DefaultFormat(media_format& format) const;

			BMediaAddOn*		fAddOn;
			media_input			fInput;

			// PCM from the mixer, 16 bit stereo interleaved
			BLocker				fLock;
			int16*				fRing;
			size_t				fRingFrames;
			size_t				fRingRead;
			size_t				fRingFill;
			sem_id				fDataSem;
	volatile bool				fStreaming;
	volatile int32				fPeak;		// loudest sample since the last stats

			thread_id			fThread;
	volatile bool				fQuit;

	static	int32				sInstances;
};


#endif	// BT_A2DP_NODE_H
