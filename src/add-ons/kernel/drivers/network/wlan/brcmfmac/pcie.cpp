/*
 * Copyright (c) 2010-2016 Broadcom Corporation
 * Copyright (c) 2017 Patrick Wildt <patrick@blueri.se>
 * SPDX-License-Identifier: ISC
 *
 * RenkuMobileOS: PCIe "msgbuf" transport for brcmfmac, used for the BCM4357
 * of the iPhone X. The ring layout, message formats and bring-up order
 * follow OpenBSD's if_bwfm_pci.c; see brcmfmac.h for the ISC licence.
 *
 * Interrupts (MSI) are not used: a kernel thread polls the completion rings.
 * Indices live in the chip's memory (TCM); rings and buffers come from the
 * DART mapped DMA pool, which is uncached for the CPU.
 */


#include "brcmf_pcie.h"
#include "brcmfmac.h"

#include <stdlib.h>
#include <string.h>


// #pragma mark - constants


enum {
	BAR0_WINDOW				= 0x80,		// config space
	BAR0_WINDOW_SIZE		= 0x1000,
	CORE_REGS				= 0x2000,	// PCIe core, at a fixed BAR0 offset

	PCIE2_MAILBOXINT		= 0x48,
	PCIE2_MAILBOXMASK		= 0x4c,
	PCIE2_H2D_MAILBOX_0		= 0x140,
	PCIE2_H2D_MAILBOX_1		= 0x144,
	PCIE64_MAILBOXINT		= 0xc30,
	PCIE64_MAILBOXMASK		= 0xc34,
	PCIE64_H2D_MAILBOX_0	= 0xa20,
	PCIE64_H2D_MAILBOX_1	= 0xa24,
	MAILBOXMASK_DEFAULT		= 0x00ff0300,	// FN0_0 | FN0_1 | D2H_DB
	MAILBOXMASK64_D2H_DB	= 0x00ff0000,
};

enum {
	SHARED_INFO				= 0x00,
		SHARED_VERSION_MASK		= 0xff,
		SHARED_HOSTRDY_DB1		= 0x10000000,
		SHARED_DAR				= 0x80000000,
	SHARED_MAX_RXBUFPOST	= 0x22,
	SHARED_RX_DATAOFFSET	= 0x24,
	SHARED_RING_INFO_ADDR	= 0x30,
	SHARED_SCRATCH_LEN		= 0x34,
	SHARED_SCRATCH_ADDR_LOW	= 0x38,
	SHARED_SCRATCH_ADDR_HIGH = 0x3c,
	SHARED_RINGUPD_LEN		= 0x40,
	SHARED_RINGUPD_ADDR_LOW	= 0x44,
	SHARED_RINGUPD_ADDR_HIGH = 0x48,
	SHARED_HOST_CAP			= 0x54,
		HOST_CAP_HOSTRDY		= 0x00000400,
		HOST_CAP_DS_NO_OOB_DW	= 0x00001000,
		HOST_CAP_DAR			= 0x00010000,
	SHARED_HOST_CAP2		= 0x70,

	RINGINFO_RINGMEM		= 0x00,
	RINGINFO_H2D_W_IDX		= 0x04,
	RINGINFO_H2D_R_IDX		= 0x08,
	RINGINFO_D2H_W_IDX		= 0x0c,
	RINGINFO_D2H_R_IDX		= 0x10,
	RINGINFO_MAX_FLOWRINGS	= 0x34,
	RINGINFO_MAX_SUBMISSION	= 0x36,

	RINGMEM_MAX_ITEM		= 0x04,
	RINGMEM_LEN_ITEMS		= 0x06,
	RINGMEM_BASE_LOW		= 0x08,
	RINGMEM_BASE_HIGH		= 0x0c,
	RINGMEM_SIZE			= 16,
};

enum {
	MSG_GEN_STATUS				= 0x01,
	MSG_RING_STATUS				= 0x02,
	MSG_FLOW_RING_CREATE		= 0x03,
	MSG_FLOW_RING_CREATE_CMPLT	= 0x04,
	MSG_FLOW_RING_DELETE_CMPLT	= 0x06,
	MSG_IOCTLPTR_REQ			= 0x09,
	MSG_IOCTLPTR_REQ_ACK		= 0x0a,
	MSG_IOCTLRESP_BUF_POST		= 0x0b,
	MSG_IOCTL_CMPLT				= 0x0c,
	MSG_EVENT_BUF_POST			= 0x0d,
	MSG_WL_EVENT				= 0x0e,
	MSG_TX_POST					= 0x0f,
	MSG_TX_STATUS				= 0x10,
	MSG_RXBUF_POST				= 0x11,
	MSG_RX_CMPLT				= 0x12,
	MSG_D2H_MAILBOX_DATA		= 0x24,
};

static const uint32 kIoctlRequestId = 0xfffe;
static const uint32 kDataBufferSize = 2048;
static const uint32 kCtlBufferSize = 8192;
static const uint32 kIoctlInputMax = 1518;
static const uint32 kPostedControl = 8;	// each of IOCTL responses, events

enum {
	FLOWRING_CLOSED = 0,
	FLOWRING_OPENING,
	FLOWRING_OPEN,
};


static inline void
put16(uint8* p, uint16 v)
{
	p[0] = v;
	p[1] = v >> 8;
}


static inline void
put32(uint8* p, uint32 v)
{
	put16(p, v);
	put16(p + 2, v >> 16);
}


static inline uint16
get16(const uint8* p)
{
	return p[0] | (p[1] << 8);
}


static inline uint32
get32(const uint8* p)
{
	return get16(p) | ((uint32)get16(p + 2) << 16);
}


static inline void
barrier()
{
	asm volatile("dsb sy" : : : "memory");
}


// #pragma mark - BrcmfPcie


BrcmfPcie::BrcmfPcie(AppleA11Pcie* bus)
	:
	fBus(bus),
	fBrcmf(NULL),
	fRegs64(false),
	fWindow(0xffffffff),
	fShared(0),
	fSharedFlags(0),
	fFlowringState(FLOWRING_CLOSED),
	fFlowringMemory(NULL),
	fTxInUse(0),
	fRxDataPosted(0),
	fIoctlPosted(0),
	fEventPosted(0),
	fIoctlBuffer(NULL),
	fTransactionId(0),
	fIoctlDone(false),
	fIoctlRxSlot(-1),
	fThread(-1),
	fStopThread(false)
{
	memset(fRx, 0, sizeof(fRx));
	memset(fTx, 0, sizeof(fTx));
	mutex_init(&fLock, "brcmfmac pcie");
	mutex_init(&fIoctlLock, "brcmfmac pcie ioctl");
	fIoctlCondition.Init(this, "brcmfmac ioctl");
	fFlowCondition.Init(this, "brcmfmac flowring");
}


BrcmfPcie::~BrcmfPcie()
{
	Stop();
	mutex_destroy(&fLock);
	mutex_destroy(&fIoctlLock);
}


// #pragma mark - register and memory access


uint32
BrcmfPcie::Read4(uint32 address)
{
	uint32 window = address & ~(BAR0_WINDOW_SIZE - 1);
	if (window != fWindow) {
		fBus->ConfigWrite(BAR0_WINDOW, window);
		fWindow = window;
	}
	return *(volatile uint32*)(fBus->Bar0() + (address & (BAR0_WINDOW_SIZE - 1)));
}


void
BrcmfPcie::Write4(uint32 address, uint32 value)
{
	uint32 window = address & ~(BAR0_WINDOW_SIZE - 1);
	if (window != fWindow) {
		fBus->ConfigWrite(BAR0_WINDOW, window);
		fWindow = window;
	}
	*(volatile uint32*)(fBus->Bar0() + (address & (BAR0_WINDOW_SIZE - 1)))
		= value;
}


uint32
BrcmfPcie::CoreRead(uint32 reg)
{
	return *(volatile uint32*)(fBus->Bar0() + CORE_REGS + reg);
}


void
BrcmfPcie::CoreWrite(uint32 reg, uint32 value)
{
	*(volatile uint32*)(fBus->Bar0() + CORE_REGS + reg) = value;
}


uint32
BrcmfPcie::TcmRead4(uint32 offset)
{
	if (offset + 4 > fBus->Bar2Size())
		return 0xffffffff;
	return *(volatile uint32*)(fBus->Bar2() + offset);
}


void
BrcmfPcie::TcmWrite4(uint32 offset, uint32 value)
{
	if (offset + 4 <= fBus->Bar2Size())
		*(volatile uint32*)(fBus->Bar2() + offset) = value;
}


uint16
BrcmfPcie::_TcmRead2(uint32 offset)
{
	if (offset + 2 > fBus->Bar2Size())
		return 0;
	return *(volatile uint16*)(fBus->Bar2() + offset);
}


void
BrcmfPcie::_TcmWrite2(uint32 offset, uint16 value)
{
	if (offset + 2 <= fBus->Bar2Size())
		*(volatile uint16*)(fBus->Bar2() + offset) = value;
}


/*!	Chip RAM is visible through BAR2 at its backplane address. Device
	memory: aligned 32 bit accesses where possible.
*/
status_t
BrcmfPcie::RamReadWrite(uint32 address, uint8* data, size_t length,
	bool write)
{
	if (address + length > fBus->Bar2Size())
		return B_BAD_ADDRESS;

	volatile uint8* tcm = fBus->Bar2() + address;
	size_t i = 0;
	while (i < length && ((address + i) & 3) != 0) {
		if (write)
			tcm[i] = data[i];
		else
			data[i] = tcm[i];
		i++;
	}
	for (; i + 4 <= length; i += 4) {
		if (write)
			*(volatile uint32*)(tcm + i) = get32(data + i);
		else
			put32(data + i, *(volatile uint32*)(tcm + i));
	}
	for (; i < length; i++) {
		if (write)
			tcm[i] = data[i];
		else
			data[i] = tcm[i];
	}
	return B_OK;
}


// #pragma mark - rings


status_t
BrcmfPcie::_SetupRing(brcmf_pcie_ring& ring, uint16 items, uint16 itemSize,
	uint32 writeIndex, uint32 readIndex, uint32 index, uint32 indexSize,
	uint32* ringMemory)
{
	ring.items = items;
	ring.itemSize = itemSize;
	ring.readPos = 0;
	ring.writePos = 0;
	ring.writeIndexAddress = writeIndex + index * indexSize;
	ring.readIndexAddress = readIndex + index * indexSize;
	_TcmWrite2(ring.readIndexAddress, 0);
	_TcmWrite2(ring.writeIndexAddress, 0);

	ring.base = (uint8*)fBus->DmaAlloc(items * itemSize, &ring.iova);
	if (ring.base == NULL)
		return B_NO_MEMORY;

	if (ringMemory != NULL) {
		TcmWrite4(*ringMemory + RINGMEM_BASE_LOW, ring.iova);
		TcmWrite4(*ringMemory + RINGMEM_BASE_HIGH, 0);
		_TcmWrite2(*ringMemory + RINGMEM_MAX_ITEM, items);
		_TcmWrite2(*ringMemory + RINGMEM_LEN_ITEMS, itemSize);
		*ringMemory += RINGMEM_SIZE;
	}
	return B_OK;
}


void*
BrcmfPcie::_Reserve(brcmf_pcie_ring& ring)
{
	ring.readPos = _TcmRead2(ring.readIndexAddress);
	int32 available;
	if (ring.readPos > ring.writePos)
		available = ring.readPos - ring.writePos;
	else
		available = ring.readPos + ring.items - ring.writePos;
	if (available <= 1)
		return NULL;

	uint8* item = ring.base + ring.writePos * ring.itemSize;
	if (++ring.writePos == ring.items)
		ring.writePos = 0;
	memset(item, 0, ring.itemSize);
	return item;
}


void
BrcmfPcie::_Cancel(brcmf_pcie_ring& ring)
{
	ring.writePos = ring.writePos == 0 ? ring.items - 1 : ring.writePos - 1;
}


void
BrcmfPcie::_RingBell()
{
	if ((fSharedFlags & SHARED_DAR) != 0)
		CoreWrite(PCIE64_H2D_MAILBOX_0, 1);
	else
		CoreWrite(PCIE2_H2D_MAILBOX_0, 1);
}


void
BrcmfPcie::_Commit(brcmf_pcie_ring& ring)
{
	barrier();
	_TcmWrite2(ring.writeIndexAddress, ring.writePos);
	barrier();
	_RingBell();
}


/*!	Handles everything the firmware wrote to a completion ring. Called with
	fLock held. Returns whether there was anything.
*/
bool
BrcmfPcie::_ProcessRing(brcmf_pcie_ring& ring)
{
	bool any = false;
	while (true) {
		uint16 writePos = _TcmRead2(ring.writeIndexAddress);
		if (writePos >= ring.items || writePos == ring.readPos)
			break;
		barrier();

		uint16 end = writePos > ring.readPos ? writePos : ring.items;
		while (ring.readPos < end) {
			_HandleMessage(ring.base + ring.readPos * ring.itemSize
				+ fRxDataOffset);
			ring.readPos++;
		}
		if (ring.readPos == ring.items)
			ring.readPos = 0;
		_TcmWrite2(ring.readIndexAddress, ring.readPos);
		any = true;
	}
	return any;
}


// #pragma mark - buffers


int32
BrcmfPcie::_RxBufferGet(bool control)
{
	int32 first = control ? BRCMF_PCIE_RX_DATA_BUFFERS : 0;
	int32 last = control ? BRCMF_PCIE_RX_BUFFERS : BRCMF_PCIE_RX_DATA_BUFFERS;
	for (int32 i = first; i < last; i++) {
		if (!fRx[i].used && fRx[i].data != NULL) {
			fRx[i].used = true;
			return i;
		}
	}
	return -1;
}


void
BrcmfPcie::_PostCtlBuffer(uint8 type)
{
	int32 slot = _RxBufferGet(true);
	if (slot < 0)
		return;
	uint8* request = (uint8*)_Reserve(fCtrlSubmit);
	if (request == NULL) {
		fRx[slot].used = false;
		return;
	}
	request[0] = type;
	put32(request + 4, slot);
	put16(request + 8, fRx[slot].size);
	put32(request + 16, fRx[slot].iova);
	put32(request + 20, 0);
	_Commit(fCtrlSubmit);
	if (type == MSG_IOCTLRESP_BUF_POST)
		fIoctlPosted++;
	else
		fEventPosted++;
}


void
BrcmfPcie::_FillRxRings()
{
	int32 dataWanted = min_c((int32)fMaxRxBufPost, BRCMF_PCIE_RX_DATA_BUFFERS);
	while (fRxDataPosted < dataWanted) {
		int32 slot = _RxBufferGet(false);
		if (slot < 0)
			break;
		uint8* request = (uint8*)_Reserve(fRxPostSubmit);
		if (request == NULL) {
			fRx[slot].used = false;
			break;
		}
		request[0] = MSG_RXBUF_POST;
		put32(request + 4, slot);
		put16(request + 10, fRx[slot].size);
		put32(request + 24, fRx[slot].iova);
		put32(request + 28, 0);
		_Commit(fRxPostSubmit);
		fRxDataPosted++;
	}

	while (fIoctlPosted < (int32)kPostedControl) {
		int32 before = fIoctlPosted;
		_PostCtlBuffer(MSG_IOCTLRESP_BUF_POST);
		if (fIoctlPosted == before)
			break;
	}
	while (fEventPosted < (int32)kPostedControl) {
		int32 before = fEventPosted;
		_PostCtlBuffer(MSG_EVENT_BUF_POST);
		if (fEventPosted == before)
			break;
	}
}


// #pragma mark - messages


void
BrcmfPcie::_HandleMessage(uint8* message)
{
	uint8 type = message[0];
	uint32 requestId = get32(message + 4);

	switch (type) {
		case MSG_IOCTLPTR_REQ_ACK:
			break;

		case MSG_IOCTL_CMPLT:
		{
			fIoctlPosted--;
			if (requestId < BRCMF_PCIE_RX_DATA_BUFFERS
				|| requestId >= BRCMF_PCIE_RX_BUFFERS) {
				break;
			}
			uint16 transaction = get16(message + 14);
			if (!fIoctlDone && fIoctlRxSlot == -2
				&& transaction == fTransactionId) {
				fIoctlStatus = (int16)get16(message + 8);
				fIoctlLength = get16(message + 12);
				fIoctlRxSlot = requestId;
				fIoctlDone = true;
				fIoctlCondition.NotifyAll();
			} else
				fRx[requestId].used = false;
			break;
		}

		case MSG_WL_EVENT:
		{
			fEventPosted--;
			if (requestId < BRCMF_PCIE_RX_DATA_BUFFERS
				|| requestId >= BRCMF_PCIE_RX_BUFFERS) {
				break;
			}
			brcmf_pcie_buffer& buffer = fRx[requestId];
			uint32 length = get16(message + 12);
			if (fRxDataOffset + length <= buffer.size)
				fBrcmf->_HandleEvent(buffer.data + fRxDataOffset, length);
			buffer.used = false;
			break;
		}

		case MSG_RX_CMPLT:
		{
			fRxDataPosted--;
			if (requestId >= BRCMF_PCIE_RX_DATA_BUFFERS)
				break;
			brcmf_pcie_buffer& buffer = fRx[requestId];
			uint32 length = get16(message + 14);
			uint32 offset = get16(message + 16);
			if (offset == 0)
				offset = fRxDataOffset;
			if (offset + length <= buffer.size)
				fBrcmf->_HandleData(buffer.data + offset, length);
			buffer.used = false;
			break;
		}

		case MSG_TX_STATUS:
			if (requestId >= 1 && requestId <= BRCMF_PCIE_TX_BUFFERS
				&& fTx[requestId - 1].used) {
				fTx[requestId - 1].used = false;
				fTxInUse--;
			}
			break;

		case MSG_FLOW_RING_CREATE_CMPLT:
		{
			uint16 status = get16(message + 8);
			if (fFlowringState == FLOWRING_OPENING) {
				fFlowringState = status == 0 ? FLOWRING_OPEN : FLOWRING_CLOSED;
				if (status != 0)
					ERROR("flowring create failed: %u\n", status);
				fFlowCondition.NotifyAll();
			}
			break;
		}

		case MSG_FLOW_RING_DELETE_CMPLT:
			fFlowringState = FLOWRING_CLOSED;
			fFlowCondition.NotifyAll();
			break;

		case MSG_D2H_MAILBOX_DATA:
			if ((get32(message + 12) & 0x10000000) != 0)
				ERROR("firmware halted\n");
			break;

		case MSG_GEN_STATUS:
		case MSG_RING_STATUS:
			TRACE("status message %#x: %u\n", type, get16(message + 8));
			break;

		default:
			TRACE("unknown message type %#x\n", type);
			break;
	}
}


// #pragma mark - poll thread


/*static*/ status_t
BrcmfPcie::_PollThread(void* self)
{
	((BrcmfPcie*)self)->_PollLoop();
	return B_OK;
}


void
BrcmfPcie::_PollLoop()
{
	while (!fStopThread) {
		uint32 status = CoreRead(fRegs64 ? PCIE64_MAILBOXINT
			: PCIE2_MAILBOXINT);
		if (status != 0 && status != 0xffffffff) {
			CoreWrite(fRegs64 ? PCIE64_MAILBOXINT : PCIE2_MAILBOXINT,
				status);
		}

		mutex_lock(&fLock);
		bool any = _ProcessRing(fCtrlComplete);
		any |= _ProcessRing(fTxComplete);
		any |= _ProcessRing(fRxComplete);
		if (any)
			_FillRxRings();
		mutex_unlock(&fLock);

		if (!any)
			snooze(1000);
	}
}


// #pragma mark - bring up


status_t
BrcmfPcie::Start(Brcmf* brcmf, uint32 sharedAddress)
{
	fBrcmf = brcmf;
	fShared = sharedAddress;
	fSharedFlags = TcmRead4(fShared + SHARED_INFO);
	uint32 version = fSharedFlags & SHARED_VERSION_MASK;
	INFO("shared area %#" B_PRIx32 ", protocol version %" B_PRIu32
		", flags %#" B_PRIx32 "\n", fShared, version, fSharedFlags);
	if (version < 5) {
		ERROR("PCIe protocol version %" B_PRIu32 " unsupported\n", version);
		return B_NOT_SUPPORTED;
	}
	if (version > 7)
		INFO("protocol version %" B_PRIu32 " is newer than known\n", version);

	if (version >= 6) {
		uint32 hostCap = version | HOST_CAP_DS_NO_OOB_DW;
		if ((fSharedFlags & SHARED_HOSTRDY_DB1) != 0)
			hostCap |= HOST_CAP_HOSTRDY;
		if ((fSharedFlags & SHARED_DAR) != 0)
			hostCap |= HOST_CAP_DAR;
		TcmWrite4(fShared + SHARED_HOST_CAP, hostCap);
		TcmWrite4(fShared + SHARED_HOST_CAP2, 0);
	}

	fMaxRxBufPost = _TcmRead2(fShared + SHARED_MAX_RXBUFPOST);
	if (fMaxRxBufPost == 0)
		fMaxRxBufPost = 255;
	fRxDataOffset = TcmRead4(fShared + SHARED_RX_DATAOFFSET);
	if (fRxDataOffset > 256)
		fRxDataOffset = 0;

	// Ring indices stay in TCM (no DMA index buffers), which every
	// firmware supports.
	uint32 ringInfo = TcmRead4(fShared + SHARED_RING_INFO_ADDR);
	uint32 ringMemory = TcmRead4(ringInfo + RINGINFO_RINGMEM);
	uint32 h2dWrite = TcmRead4(ringInfo + RINGINFO_H2D_W_IDX);
	uint32 h2dRead = TcmRead4(ringInfo + RINGINFO_H2D_R_IDX);
	uint32 d2hWrite = TcmRead4(ringInfo + RINGINFO_D2H_W_IDX);
	uint32 d2hRead = TcmRead4(ringInfo + RINGINFO_D2H_R_IDX);
	if (version >= 6)
		fMaxFlowrings = _TcmRead2(ringInfo + RINGINFO_MAX_FLOWRINGS);
	else
		fMaxFlowrings = _TcmRead2(ringInfo + RINGINFO_MAX_FLOWRINGS) - 2;
	fIndexSize = 4;
	fH2dWriteIndex = h2dWrite;
	fH2dReadIndex = h2dRead;
	TRACE("ring info %#" B_PRIx32 ", %" B_PRIu32 " flowrings\n", ringInfo,
		fMaxFlowrings);
	if (fMaxFlowrings == 0)
		return B_BAD_DATA;

	status_t status = _SetupRing(fCtrlSubmit, 64, 40, h2dWrite, h2dRead, 0,
		fIndexSize, &ringMemory);
	if (status == B_OK) {
		status = _SetupRing(fRxPostSubmit, 512, 32, h2dWrite, h2dRead, 1,
			fIndexSize, &ringMemory);
	}
	if (status == B_OK) {
		status = _SetupRing(fCtrlComplete, 64, 24, d2hWrite, d2hRead, 0,
			fIndexSize, &ringMemory);
	}
	if (status == B_OK) {
		status = _SetupRing(fTxComplete, 512, version >= 7 ? 24 : 16,
			d2hWrite, d2hRead, 1, fIndexSize, &ringMemory);
	}
	if (status == B_OK) {
		status = _SetupRing(fRxComplete, 512, version >= 7 ? 40 : 32,
			d2hWrite, d2hRead, 2, fIndexSize, &ringMemory);
	}
	if (status != B_OK)
		return status;

	uint32 iova;
	if (fBus->DmaAlloc(8, &iova) == NULL)
		return B_NO_MEMORY;
	TcmWrite4(fShared + SHARED_SCRATCH_ADDR_LOW, iova);
	TcmWrite4(fShared + SHARED_SCRATCH_ADDR_HIGH, 0);
	TcmWrite4(fShared + SHARED_SCRATCH_LEN, 8);
	if (fBus->DmaAlloc(1024, &iova) == NULL)
		return B_NO_MEMORY;
	TcmWrite4(fShared + SHARED_RINGUPD_ADDR_LOW, iova);
	TcmWrite4(fShared + SHARED_RINGUPD_ADDR_HIGH, 0);
	TcmWrite4(fShared + SHARED_RINGUPD_LEN, 1024);

	// buffers
	for (int32 i = 0; i < BRCMF_PCIE_RX_BUFFERS; i++) {
		uint32 size = i < BRCMF_PCIE_RX_DATA_BUFFERS ? kDataBufferSize
			: kCtlBufferSize;
		fRx[i].data = (uint8*)fBus->DmaAlloc(size, &fRx[i].iova);
		if (fRx[i].data == NULL)
			return B_NO_MEMORY;
		fRx[i].size = size;
	}
	for (int32 i = 0; i < BRCMF_PCIE_TX_BUFFERS; i++) {
		fTx[i].data = (uint8*)fBus->DmaAlloc(kDataBufferSize, &fTx[i].iova);
		if (fTx[i].data == NULL)
			return B_NO_MEMORY;
		fTx[i].size = kDataBufferSize;
	}
	fIoctlBuffer = (uint8*)fBus->DmaAlloc(kCtlBufferSize, &fIoctlIova);
	fFlowringMemory = (uint8*)fBus->DmaAlloc(512 * 48, &fFlowringIova);
	if (fIoctlBuffer == NULL || fFlowringMemory == NULL)
		return B_NO_MEMORY;

	// interrupts stay masked on the host side, but the firmware wants the
	// doorbells enabled
	if (fRegs64)
		CoreWrite(PCIE64_MAILBOXMASK, MAILBOXMASK64_D2H_DB);
	else
		CoreWrite(PCIE2_MAILBOXMASK, MAILBOXMASK_DEFAULT);
	if ((fSharedFlags & SHARED_HOSTRDY_DB1) != 0) {
		if ((fSharedFlags & SHARED_DAR) != 0)
			CoreWrite(PCIE64_H2D_MAILBOX_1, 1);
		else
			CoreWrite(PCIE2_H2D_MAILBOX_1, 1);
	}

	mutex_lock(&fLock);
	_FillRxRings();
	mutex_unlock(&fLock);

	fStopThread = false;
	fThread = spawn_kernel_thread(_PollThread, "brcmfmac pcie poll",
		B_REAL_TIME_DISPLAY_PRIORITY, this);
	if (fThread < 0)
		return fThread;
	resume_thread(fThread);
	return B_OK;
}


void
BrcmfPcie::Stop()
{
	if (fThread >= 0) {
		fStopThread = true;
		status_t result;
		wait_for_thread(fThread, &result);
		fThread = -1;
	}
}


// #pragma mark - control


status_t
BrcmfPcie::Dcmd(uint32 command, bool set, void* data, size_t length,
	size_t* _replyLength)
{
	if (fThread < 0)
		return B_NO_INIT;
	if (length > kCtlBufferSize)
		return B_BAD_VALUE;

	MutexLocker ioctlLocker(fIoctlLock);

	size_t input = min_c(length, (size_t)kIoctlInputMax);
	if (data != NULL)
		memcpy(fIoctlBuffer, data, input);
	else
		memset(fIoctlBuffer, 0, input);

	ConditionVariableEntry entry;
	fIoctlCondition.Add(&entry);

	{
		MutexLocker locker(fLock);
		uint8* request = (uint8*)_Reserve(fCtrlSubmit);
		if (request == NULL)
			return B_BUSY;
		fTransactionId++;
		fIoctlDone = false;
		fIoctlRxSlot = -2;		// waiting
		request[0] = MSG_IOCTLPTR_REQ;
		put32(request + 4, kIoctlRequestId);
		put32(request + 8, command);
		put16(request + 12, fTransactionId);
		put16(request + 14, input);
		put16(request + 16, length);
		put32(request + 24, fIoctlIova);
		put32(request + 28, 0);
		_Commit(fCtrlSubmit);
	}

	bigtime_t timeout = system_time() + 2000000;
	while (!fIoctlDone) {
		status_t status = entry.Wait(B_ABSOLUTE_TIMEOUT, timeout);
		if (fIoctlDone)
			break;
		if (status == B_TIMED_OUT) {
			MutexLocker locker(fLock);
			fIoctlRxSlot = -1;
			ERROR("no reply to command %" B_PRIu32 "\n", command);
			return B_TIMED_OUT;
		}
		fIoctlCondition.Add(&entry);
	}

	MutexLocker locker(fLock);
	int32 slot = fIoctlRxSlot;
	fIoctlRxSlot = -1;
	size_t replyLength = min_c((size_t)fIoctlLength, (size_t)fRx[slot].size);
	if (!set && data != NULL)
		memcpy(data, fRx[slot].data, min_c(length, replyLength));
	fRx[slot].used = false;
	_FillRxRings();
	locker.Unlock();

	if (fIoctlStatus < 0) {
		TRACE("command %" B_PRIu32 " failed: %d\n", command, fIoctlStatus);
		return B_ERROR;
	}
	if (_replyLength != NULL)
		*_replyLength = replyLength;
	return B_OK;
}


// #pragma mark - data


/*!	Station mode needs a single flow ring (FIFO 0, best effort). It is
	created with the first frame. Called with fLock held.
*/
status_t
BrcmfPcie::_OpenFlowring(const uint8* frame)
{
	if (fFlowringState == FLOWRING_OPEN)
		return B_OK;

	if (fFlowringState == FLOWRING_CLOSED) {
		uint32 flowId = 0;
		fFlowring.base = fFlowringMemory;
		fFlowring.iova = fFlowringIova;
		fFlowring.items = 512;
		fFlowring.itemSize = 48;
		fFlowring.readPos = 0;
		fFlowring.writePos = 0;
		fFlowring.writeIndexAddress = fH2dWriteIndex + (flowId + 2)
			* fIndexSize;
		fFlowring.readIndexAddress = fH2dReadIndex + (flowId + 2)
			* fIndexSize;
		_TcmWrite2(fFlowring.readIndexAddress, 0);
		_TcmWrite2(fFlowring.writeIndexAddress, 0);

		uint8* request = (uint8*)_Reserve(fCtrlSubmit);
		if (request == NULL)
			return B_BUSY;
		request[0] = MSG_FLOW_RING_CREATE;
		memcpy(request + 8, frame, 6);				// destination
		memcpy(request + 14, fBrcmf->MacAddress(), 6);
		request[20] = 0;							// TID
		put16(request + 22, flowId + 2);
		put16(request + 28, fFlowring.items);
		put16(request + 30, fFlowring.itemSize);
		put32(request + 32, fFlowring.iova);
		put32(request + 36, 0);
		fFlowringState = FLOWRING_OPENING;
		_Commit(fCtrlSubmit);
	}

	bigtime_t timeout = system_time() + 1000000;
	while (fFlowringState == FLOWRING_OPENING) {
		ConditionVariableEntry entry;
		fFlowCondition.Add(&entry);
		mutex_unlock(&fLock);
		status_t status = entry.Wait(B_ABSOLUTE_TIMEOUT, timeout);
		mutex_lock(&fLock);
		if (status == B_TIMED_OUT && fFlowringState == FLOWRING_OPENING) {
			fFlowringState = FLOWRING_CLOSED;
			return B_TIMED_OUT;
		}
	}
	return fFlowringState == FLOWRING_OPEN ? B_OK : B_ERROR;
}


status_t
BrcmfPcie::Send(net_buffer* buffer)
{
	size_t size = buffer->size;
	if (size < 14 || size > kDataBufferSize)
		return B_BAD_VALUE;

	MutexLocker locker(fLock);

	int32 slot = -1;
	for (int32 i = 0; i < BRCMF_PCIE_TX_BUFFERS; i++) {
		if (!fTx[i].used) {
			slot = i;
			break;
		}
	}
	if (slot < 0)
		return B_BUSY;

	brcmf_pcie_buffer& tx = fTx[slot];
	if (gBufferModule->read(buffer, 0, tx.data, size) != B_OK)
		return B_BAD_DATA;

	status_t status = _OpenFlowring(tx.data);
	if (status != B_OK)
		return status;

	uint8* request = (uint8*)_Reserve(fFlowring);
	if (request == NULL)
		return B_BUSY;
	tx.used = true;
	fTxInUse++;

	request[0] = MSG_TX_POST;
	put32(request + 4, slot + 1);
	memcpy(request + 8, tx.data, 14);				// Ethernet header
	request[22] = 1;								// 802.3 frame, priority 0
	request[23] = 1;								// one segment
	put32(request + 32, tx.iova + 14);
	put32(request + 36, 0);
	put16(request + 42, size - 14);
	_Commit(fFlowring);
	locker.Unlock();

	gBufferModule->free(buffer);
	return B_OK;
}
