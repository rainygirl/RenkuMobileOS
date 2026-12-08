/*
 * RenkuMobileOS: PCIe transport for the brcmfmac driver, and the Apple A11
 * (T8015) platform pieces it needs on the iPhone X: SMC (WL_REG_ON), the
 * "apcie" root complex (port 3), its DART and a DMA pool.
 *
 * The msgbuf protocol follows OpenBSD's bwfm(4) (if_bwfm_pci.c,
 * if_bwfm_pci.h, Patrick Wildt, ISC). The A11 register facts come from the
 * device's own device tree (ADT) and were checked against the Sandcastle
 * and Hoolock projects; no code was taken from GPL sources.
 *
 * Distributed under the terms of the ISC license (see brcmfmac.h).
 */
#ifndef BRCMF_PCIE_H
#define BRCMF_PCIE_H


#include <KernelExport.h>
#include <OS.h>

#include <condition_variable.h>
#include <lock.h>
#include <net_buffer.h>


class Brcmf;


// #pragma mark - Apple A11 platform (apple_a11.cpp)


class AppleA11Pcie {
public:
								AppleA11Pcie();
								~AppleA11Pcie();

	static	bool				IsPresent();

			status_t			Init();

			// endpoint configuration space
			uint32				ConfigRead(uint32 offset);
			void				ConfigWrite(uint32 offset, uint32 value);

			volatile uint8*		Bar0() const { return fBar0; }
			size_t				Bar0Size() const { return fBar0Size; }
			volatile uint8*		Bar2() const { return fBar2; }
			size_t				Bar2Size() const { return fBar2Size; }
			uint16				DeviceId() const { return fDeviceId; }

			// DMA memory: device visible through the DART, uncached for the
			// CPU (Normal non-cacheable), never freed
			void*				DmaAlloc(size_t size, uint32* _iova);

private:
			status_t			_MapAll();
			status_t			_PowerOn();
			status_t			_WlanRegOn();
			status_t			_PortUp();
			status_t			_Enumerate();
			status_t			_SetupDart();

			void				_SetGpio(uint32 pin, bool value);
			bool				_GetGpio(uint32 pin);

private:
			area_id				fAreas[16];
			int32				fAreaCount;

			volatile uint8*		fConfig;
			volatile uint8*		fPort;
			volatile uint8*		fPhy[3];
			volatile uint8*		fDart;
			volatile uint8*		fGpio;
			volatile uint8*		fPmgr;

			uint32				fBus;
			uint16				fDeviceId;
			volatile uint8*		fBar0;
			size_t				fBar0Size;
			volatile uint8*		fBar2;
			size_t				fBar2Size;

			uint8*				fPool;
			phys_addr_t			fPoolPhys;
			size_t				fPoolUsed;
};


status_t	apple_smc_write_key(uint32 key, const void* data, size_t size);


// #pragma mark - msgbuf transport (pcie.cpp)


struct brcmf_pcie_ring {
	uint8*		base;
	uint32		iova;
	uint16		items;
	uint16		itemSize;
	uint16		readPos;
	uint16		writePos;
	uint32		readIndexAddress;	// in TCM
	uint32		writeIndexAddress;
};


struct brcmf_pcie_buffer {
	uint8*		data;
	uint32		iova;
	uint32		size;
	bool		used;
};


#define BRCMF_PCIE_RX_DATA_BUFFERS	64
#define BRCMF_PCIE_RX_CTL_BUFFERS	16
#define BRCMF_PCIE_RX_BUFFERS \
	(BRCMF_PCIE_RX_DATA_BUFFERS + BRCMF_PCIE_RX_CTL_BUFFERS)
#define BRCMF_PCIE_TX_BUFFERS		128
#define BRCMF_PCIE_FLOWRINGS		4


class BrcmfPcie {
public:
								BrcmfPcie(AppleA11Pcie* bus);
								~BrcmfPcie();

			// backplane access (BAR0 window, BAR2 = TCM)
			uint32				Read4(uint32 address);
			void				Write4(uint32 address, uint32 value);
			status_t			RamReadWrite(uint32 address, uint8* data,
									size_t length, bool write);
			uint32				ConfigRead(uint32 offset)
									{ return fBus->ConfigRead(offset); }
			void				ConfigWrite(uint32 offset, uint32 value)
									{ fBus->ConfigWrite(offset, value); }

			uint32				TcmRead4(uint32 offset);
			void				TcmWrite4(uint32 offset, uint32 value);
			size_t				TcmSize() const { return fBus->Bar2Size(); }

			// PCIe core registers (BAR0 + 0x2000)
			uint32				CoreRead(uint32 reg);
			void				CoreWrite(uint32 reg, uint32 value);
			void				SetRegs64(bool regs64) { fRegs64 = regs64; }
			void				InvalidateWindow() { fWindow = 0xffffffff; }

			// protocol
			status_t			Start(Brcmf* brcmf, uint32 sharedAddress);
			void				Stop();
			status_t			Dcmd(uint32 command, bool set, void* data,
									size_t length, size_t* _replyLength);
			status_t			Send(net_buffer* buffer);

private:
			uint16				_TcmRead2(uint32 offset);
			void				_TcmWrite2(uint32 offset, uint16 value);

			status_t			_SetupRing(brcmf_pcie_ring& ring,
									uint16 items, uint16 itemSize,
									uint32 writeIndex, uint32 readIndex,
									uint32 index, uint32 indexSize,
									uint32* ringMemory);
			void*				_Reserve(brcmf_pcie_ring& ring);
			void				_Commit(brcmf_pcie_ring& ring);
			void				_Cancel(brcmf_pcie_ring& ring);
			void				_RingBell();

			int32				_RxBufferGet(bool control);
			void				_FillRxRings();
			void				_PostCtlBuffer(uint8 type);
			bool				_ProcessRing(brcmf_pcie_ring& ring);
			void				_HandleMessage(uint8* message);

			status_t			_OpenFlowring(const uint8* frame);

	static	status_t			_PollThread(void* self);
			void				_PollLoop();

private:
			AppleA11Pcie*		fBus;
			Brcmf*				fBrcmf;
			bool				fRegs64;
			uint32				fWindow;

			uint32				fShared;
			uint32				fSharedFlags;
			uint32				fRxDataOffset;
			uint32				fMaxRxBufPost;
			uint32				fMaxFlowrings;
			uint32				fH2dWriteIndex;
			uint32				fH2dReadIndex;
			uint32				fIndexSize;

			brcmf_pcie_ring		fCtrlSubmit;
			brcmf_pcie_ring		fRxPostSubmit;
			brcmf_pcie_ring		fCtrlComplete;
			brcmf_pcie_ring		fTxComplete;
			brcmf_pcie_ring		fRxComplete;
			brcmf_pcie_ring		fFlowring;
			int32				fFlowringState;
			uint8*				fFlowringMemory;
			uint32				fFlowringIova;

			brcmf_pcie_buffer	fRx[BRCMF_PCIE_RX_BUFFERS];
			brcmf_pcie_buffer	fTx[BRCMF_PCIE_TX_BUFFERS];
			int32				fTxInUse;
			int32				fRxDataPosted;
			int32				fIoctlPosted;
			int32				fEventPosted;

			uint8*				fIoctlBuffer;
			uint32				fIoctlIova;
			uint16				fTransactionId;
			bool				fIoctlDone;
			int16				fIoctlStatus;
			uint16				fIoctlLength;
			int32				fIoctlRxSlot;

			mutex				fLock;			// rings and buffers
			mutex				fIoctlLock;
			ConditionVariable	fIoctlCondition;
			ConditionVariable	fFlowCondition;

			thread_id			fThread;
			volatile bool		fStopThread;
};


#endif	// BRCMF_PCIE_H
