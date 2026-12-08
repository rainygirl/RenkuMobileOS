/*
 * RenkuMobileOS: A2DP source side of one link to a sink (AVDTP over L2CAP).
 * Distributed under the terms of the MIT License.
 */
#ifndef BT_A2DP_LINK_H
#define BT_A2DP_LINK_H


#include <SupportDefs.h>

#include <bluetooth/bluetooth.h>

#include "Sbc.h"


class A2dpLink {
public:
								A2dpLink();
								~A2dpLink();

			// signaling: discover, capabilities, configuration, open, the
			// media channel, start
			status_t			Open(const bdaddr_t& address);
			void				Close();
			bool				IsOpen() const { return fMedia >= 0; }

			const sbc_config&	Config() const { return fConfig; }
			size_t				MediaMTU() const { return fMediaMTU; }
			void				SetMediaMTU(size_t mtu) { fMediaMTU = mtu; }

			// one RTP media packet
			status_t			Send(const void* data, size_t length);

			// answers commands from the sink; false once it has closed the
			// stream (or the link is gone)
			bool				Poll(bigtime_t timeout);
			bool				Suspended() const { return fSuspended; }

private:
			int					_Connect(const bdaddr_t& address);
			status_t			_Command(uint8 signal, const uint8* data,
									size_t length, uint8* reply,
									size_t* replyLength);
			bool				_HandleIncoming(const uint8* packet,
									size_t length);
			void				_Respond(uint8 label, uint8 signal,
									uint8 type, const uint8* data,
									size_t length);
			status_t			_ChooseConfig(const uint8* capabilities,
									size_t length, uint8 codec[4]);

			int					fSignal;
			int					fMedia;
			uint8				fLabel;
			uint8				fRemoteSeid;
			bool				fSuspended;
			sbc_config			fConfig;
			uint8				fCodec[4];
			size_t				fMediaMTU;
};


#endif	// BT_A2DP_LINK_H
