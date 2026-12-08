/*
 * RenkuMobileOS: Bluetooth on iPhone X (D221), an H4 (UART) transport for
 * the Haiku Bluetooth stack.
 *
 * The Broadcom controller sits on UART1, 115200 baud after power on; open
 * moves it to 1.5 Mbaud (vendor command 0xfc18) with RTS/CTS flow control,
 * which audio streaming needs. Its power switch
 * (BT_REG_ON) is GPIO 9 of the PMU, which iOS drives through the SMC (key
 * "gP09"); here the PMU is told directly over the SPMI bus. BT_WAKE is AP
 * GPIO 2. The controller runs its ROM firmware: no patch RAM is loaded.
 *
 * Published as /dev/bluetooth/h4/apple_bt/0, which bluetooth_server watches. The
 * controller is powered while the device is open.
 *
 * The HCI module does no ACL flow control and fragments at 48 bytes, so this
 * driver reads the controller's ACL buffer size and count at open, gives the
 * size to the HCI module and holds ACL packets back while all the
 * controller's buffers are in use (Number Of Completed Packets frees them).
 */


#include <Drivers.h>
#include <KernelExport.h>
#include <OS.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <lock.h>
#include <util/AutoLock.h>

#include <FindDirectory.h>
#include <fcntl.h>
#include <unistd.h>

#include <bluetooth/HCI/btHCI.h>
#include <bluetooth/HCI/btHCI_transport.h>
#include <net_buffer.h>


#define TRACE(x...) dprintf("apple_bt: " x)


int32 api_version = B_CUR_DRIVER_API_VERSION;

// UART1 (Samsung style, ADT arm-io/uart1)
static const phys_addr_t kUartBase = 0x22e604000ULL;
enum {
	ULCON = 0x00, UCON = 0x04, UFCON = 0x08, UMCON = 0x0c,
	UTRSTAT = 0x10, UERSTAT = 0x14, UFSTAT = 0x18, UTXH = 0x20, URXH = 0x24, UBRDIV = 0x28
};
static const uint32 kRxReady = 1 << 0;		// UTRSTAT
static const uint32 kTxEmpty = 1 << 2;		// UTRSTAT
static const uint32 kAutoFlowControl = 1 << 4;	// UMCON
// 24 MHz reference: baud = 24 MHz / (16 * (UBRDIV + 1))
static const uint32 kDivisor115200 = 12;
static const uint32 kHighBaud = 1500000;
static const uint32 kDivisorHigh = 0;
static const uint32 kTxFull = 1 << 9;		// UFSTAT

// AP GPIO pin registers. BT_WAKE is GPIO 2 (bit 0 is the output level).
// UART1 RTS is pin 213 (ADT uart1 "function-rts"): iBoot leaves it a GPIO
// output, low, so the controller never pauses; it has to be switched to the
// UART (peripheral function 1) for RTS/CTS flow control.
static const phys_addr_t kGpioBase = 0x233100000ULL;
static const uint32 kBtWakePin = 2;
static const uint32 kUartRtsPin = 213;
static const uint32 kPinPeripheralMask = 0x60;
static const uint32 kPinPeripheral1 = 0x20;
static const uint32 kPinModeMask = 0x0e;

// PMU over SPMI: GPIO configuration registers from 0x1a00, two bytes per
// GPIO from GPIO 1; 0x80 is a push-pull output, bit 0 its level
static const phys_addr_t kSpmiBase = 0x235180700ULL;
static const uint32 kPmuSid = 0xf;
static const uint32 kPmuBtRegOn = 0x1a00 + (9 - 1) * 2;

static const char* kDeviceNames[] = { "bluetooth/h4/apple_bt/0", NULL };

static bt_hci_module_info* sHci = NULL;
static net_buffer_module_info* sBufferModule = NULL;

static area_id sAreas[3] = { -1, -1, -1 };
static volatile uint8* sUart = NULL;
static volatile uint32* sGpio = NULL;
static volatile uint8* sSpmi = NULL;

static int32 sOpen = 0;
static bluetooth_device* sDevice = NULL;
static hci_id sHciId = -1;
static thread_id sRxThread = -1;
static volatile bool sRunning = false;
static mutex sTxLock = MUTEX_INITIALIZER("apple_bt tx");

// ACL flow control: one count per free controller buffer
static sem_id sAclSem = -1;
static int32 sAclMax = 0;
static uint16 sAclMtu = 0;


static inline uint32
uart_read(uint32 reg)
{
	return *(volatile uint32*)(sUart + reg);
}


static inline void
uart_write(uint32 reg, uint32 value)
{
	*(volatile uint32*)(sUart + reg) = value;
}


static volatile uint8*
map(int index, const char* name, phys_addr_t physical)
{
	phys_addr_t page = physical & ~(phys_addr_t)(B_PAGE_SIZE - 1);
	void* virt;
	sAreas[index] = map_physical_memory(name, page, B_PAGE_SIZE,
		B_ANY_KERNEL_ADDRESS | B_UNCACHED_MEMORY,
		B_KERNEL_READ_AREA | B_KERNEL_WRITE_AREA, &virt);
	if (sAreas[index] < 0)
		return NULL;
	return (volatile uint8*)virt + (physical - page);
}


static status_t
pmu_write(uint32 reg, uint8 value)
{
	volatile uint32* spmi = (volatile uint32*)sSpmi;
	// extended register write long of one byte, then the data word
	spmi[1] = 0x30 | (kPmuSid << 8) | (reg << 16) | (1u << 15);
	spmi[1] = value;
	for (int i = 0; (spmi[0] & (1u << 24)) != 0; i++) {
		if (i > 10000)
			return B_TIMED_OUT;
		spin(10);
	}
	(void)spmi[2];
	return B_OK;
}


static void
power(bool on)
{
	if (on) {
		pmu_write(kPmuBtRegOn, 0x80);
		snooze(20000);
		pmu_write(kPmuBtRegOn, 0x81);
		sGpio[kBtWakePin] |= 1;
		snooze(250000);		// controller boot
	} else {
		sGpio[kBtWakePin] &= ~1u;
		pmu_write(kPmuBtRegOn, 0x80);
	}
}


static void
uart_send(uint8 type, const uint8* data, size_t length)
{
	if (type == 0x01 && length >= 3)
		TRACE("tx command %#06x, %d bytes\n", data[0] | (data[1] << 8), data[2]);
	MutexLocker _(sTxLock);
	for (size_t i = 0; i <= length; i++) {
		bigtime_t end = system_time() + 100000;
		while ((uart_read(UFSTAT) & kTxFull) != 0) {
			if (system_time() > end)
				return;
			spin(20);
		}
		uart_write(UTXH, i == 0 ? type : data[i - 1]);
	}
}


/*!	Number Of Completed Packets gives controller buffers back; a
	disconnection frees all of them (one link at a time is assumed).
*/
static void
acl_flow_event(const uint8* packet, size_t length)
{
	if (packet[0] == 0x13 && length >= 3) {
		if (sAclSem < 0)
			return;
		int32 freed = 0;
		for (int32 i = 0; i < packet[2] && 3 + 4 * i + 3 < (int32)length; i++)
			freed += packet[3 + 4 * i + 2] | (packet[3 + 4 * i + 3] << 8);
		int32 count;
		get_sem_count(sAclSem, &count);
		if (count + freed > sAclMax)
			freed = sAclMax - count;
		if (freed > 0)
			release_sem_etc(sAclSem, freed, B_DO_NOT_RESCHEDULE);
	} else if (packet[0] == 0x05 && sAclSem >= 0) {
		int32 count;
		get_sem_count(sAclSem, &count);
		if (count < sAclMax)
			release_sem_etc(sAclSem, sAclMax - count, B_DO_NOT_RESCHEDULE);
	} else if (packet[0] == 0x0e && length >= 6) {
		TRACE("rx command complete %#06x, status %#x, %d bytes\n",
			packet[3] | (packet[4] << 8), packet[5], (int)length);
	} else if (packet[0] == 0xff || packet[0] == 0x10) {
		// vendor events and Flush Occurred come many a second while
		// streaming: count the flushes instead of logging each
		if (packet[0] == 0x10) {
			static int32 sFlushes = 0;
			if ((++sFlushes % 100) == 1)
				TRACE("%d packets flushed so far\n", (int)sFlushes);
		}
	} else {
		TRACE("rx event %#04x: %02x %02x %02x %02x\n", packet[0],
			packet[2], packet[3], packet[4], packet[5]);
	}
}


/*!	Logs L2CAP signalling (channel 1) in an ACL packet: the commands that
	set up a channel, for following a connection that does not come up.
	\a packet starts at the ACL header.
*/
static void
trace_l2cap_signal(const char* direction, const uint8* packet, size_t length)
{
	// ACL header (4), L2CAP header: length (2), channel (2)
	if (length < 12)
		return;
	uint16 flags = packet[1] >> 4;
	uint16 channel = packet[6] | (packet[7] << 8);
	if (channel != 1 || (flags & 0x3) == 1)
		return;
	const uint8* command = packet + 8;
	size_t left = length - 8;
	char data[3 * 12 + 1] = {};
	for (size_t i = 4; i < left && i < 16; i++)
		sprintf(data + 3 * (i - 4), "%02x ", command[i]);
	dprintf("apple_bt: %s l2cap code %#04x ident %d: %s\n", direction,
		command[0], command[1], data);
}


/*!	Before the HCI module has the controller: sends a command and polls for
	its Command Complete. Returns the length of the return parameters copied
	to \a reply (status first), or an error.
*/
static ssize_t
sync_command(uint16 opcode, const uint8* parameters, uint8 length,
	uint8* reply, size_t replySize, bigtime_t timeout = 300000)
{
	uint8 command[3 + 255];
	command[0] = opcode & 0xff;
	command[1] = opcode >> 8;
	command[2] = length;
	if (length > 0)
		memcpy(command + 3, parameters, length);
	uart_send(0x01, command, 3 + length);

	uint8 packet[2 + 255];
	size_t have = 0;
	size_t need = 0;
	int32 h4Type = -1;
	bigtime_t end = system_time() + timeout;
	while (system_time() < end) {
		if ((uart_read(UTRSTAT) & kRxReady) == 0) {
			spin(10);
			continue;
		}
		uint8 byte = uart_read(URXH);
		if (h4Type < 0) {
			// only events come before there is a connection
			if (byte == 0x04) {
				h4Type = byte;
				have = 0;
				need = 2;
			}
			continue;
		}
		packet[have++] = byte;
		if (have == 2)
			need = 2 + packet[1];
		if (have < need)
			continue;
		h4Type = -1;
		// Command Complete: num packets, opcode, return parameters
		if (packet[0] == 0x0e && have >= 5
			&& (packet[3] | (packet[4] << 8)) == opcode) {
			size_t size = have - 5;
			if (size > replySize)
				size = replySize;
			memcpy(reply, packet + 5, size);
			return size;
		}
		// Command Status with an error
		if (packet[0] == 0x0f && have >= 6
			&& (packet[4] | (packet[5] << 8)) == opcode && packet[2] != 0)
			return B_ERROR;
	}
	return B_TIMED_OUT;
}


static void
wait_tx_empty()
{
	bigtime_t end = system_time() + 100000;
	while ((uart_read(UTRSTAT) & kTxEmpty) == 0 && system_time() < end)
		spin(10);
}


/*!	Resets the controller, reads its ACL buffers and moves the link to
	kHighBaud. On a failure at the new speed the controller is power cycled
	and stays at 115200.
*/
/*!	Reads the controller's patch (Broadcom .hcd: a list of HCI commands,
	opcode (2, little endian), length (1), parameters) from
	data/firmware/brcm. The file is Apple's, so it is never part of the
	sources: install.sh takes it out of the device's own iOS.
*/
static int
open_firmware(const char* name)
{
	static const directory_which kDirectories[] = {
		B_SYSTEM_NONPACKAGED_DATA_DIRECTORY,
		B_SYSTEM_DATA_DIRECTORY,
	};
	int fd = -1;
	char path[B_PATH_NAME_LENGTH];
	for (size_t i = 0; i < B_COUNT_OF(kDirectories) && fd < 0; i++) {
		char base[B_PATH_NAME_LENGTH];
		if (find_directory(kDirectories[i], -1, false, base, sizeof(base))
				!= B_OK)
			continue;
		snprintf(path, sizeof(path), "%s/firmware/brcm/%s", base, name);
		fd = open(path, O_RDONLY);
	}
	return fd;
}


static status_t
read_patch(uint8** _data, size_t* _size)
{
	int fd = open_firmware("bcm4357-bt.hcd");
	if (fd < 0)
		return B_ENTRY_NOT_FOUND;

	off_t size = lseek(fd, 0, SEEK_END);
	lseek(fd, 0, SEEK_SET);
	if (size <= 0 || size > 1024 * 1024) {
		close(fd);
		return B_BAD_DATA;
	}
	uint8* data = (uint8*)malloc(size);
	if (data == NULL) {
		close(fd);
		return B_NO_MEMORY;
	}
	ssize_t bytesRead = read(fd, data, size);
	close(fd);
	if (bytesRead != size) {
		free(data);
		return B_IO_ERROR;
	}
	*_data = data;
	*_size = size;
	return B_OK;
}


static void
trace_version(const char* when)
{
	// status, HCI version, HCI revision (2), LMP version, manufacturer (2),
	// LMP subversion (2)
	uint8 reply[16];
	ssize_t length = sync_command(0x1001, NULL, 0, reply, sizeof(reply));
	if (length >= 9 && reply[0] == 0) {
		TRACE("%s: HCI %u rev %#x, LMP %u subversion %#x, manufacturer %u\n",
			when, reply[1], reply[2] | (reply[3] << 8), reply[4],
			reply[7] | (reply[8] << 8), reply[5] | (reply[6] << 8));
	}
	// Broadcom names the chip and the patch in the local name
	uint8 name[255];
	length = sync_command(0x0c14, NULL, 0, name, sizeof(name));
	if (length > 1 && name[0] == 0) {
		name[length < (ssize_t)sizeof(name) ? length : sizeof(name) - 1] = 0;
		TRACE("%s: name \"%s\"\n", when, (const char*)name + 1);
	}
}


/*!	Broadcom's patch RAM download, the controller at 115200 baud and reset:
	Download Minidriver, the patch's own commands (Write RAM ...) one by one,
	each answered, the last one Launch RAM; the controller then restarts
	with the patch, at 115200 baud.
*/
static status_t
load_patch()
{
	uint8* patch;
	size_t size;
	status_t status = read_patch(&patch, &size);
	if (status != B_OK) {
		TRACE("no patch (%s): running the ROM firmware\n", strerror(status));
		return status;
	}

	uint8 reply[16];
	// download at the high rate: Launch RAM restarts the controller at
	// 115200 baud anyway
	uint8 speed[6] = { 0, 0, (uint8)(kHighBaud & 0xff),
		(uint8)((kHighBaud >> 8) & 0xff), (uint8)((kHighBaud >> 16) & 0xff),
		(uint8)(kHighBaud >> 24) };
	ssize_t length = sync_command(0xfc18, speed, sizeof(speed), reply,
		sizeof(reply));
	if (length >= 1 && reply[0] == 0) {
		wait_tx_empty();
		uart_write(UBRDIV, kDivisorHigh);
		snooze(10000);
		while ((uart_read(UTRSTAT) & kRxReady) != 0)
			uart_read(URXH);
	}

	length = sync_command(0xfc2e, NULL, 0, reply, sizeof(reply));
	if (length < 1 || reply[0] != 0) {
		TRACE("Download Minidriver refused\n");
		uart_write(UBRDIV, kDivisor115200);
		free(patch);
		return B_ERROR;
	}
	snooze(50000);

	size_t offset = 0;
	int32 commands = 0;
	status = B_OK;
	while (offset + 3 <= size) {
		uint16 opcode = patch[offset] | (patch[offset + 1] << 8);
		uint8 count = patch[offset + 2];
		if (offset + 3 + count > size) {
			status = B_BAD_DATA;
			break;
		}
		length = sync_command(opcode, patch + offset + 3, count, reply,
			sizeof(reply), 1000000);
		if (opcode == 0xfc4e) {
			// Launch RAM: the controller may restart before it answers
			commands++;
			offset += 3 + count;
			break;
		}
		if (length < 1 || reply[0] != 0) {
			TRACE("patch command %#06x at %zu failed (%d)\n", opcode, offset,
				(int)length);
			status = B_ERROR;
			break;
		}
		commands++;
		offset += 3 + count;
	}
	free(patch);
	if (status != B_OK) {
		uart_write(UBRDIV, kDivisor115200);
		return status;
	}

	wait_tx_empty();
	uart_write(UBRDIV, kDivisor115200);
	snooze(250000);
	while ((uart_read(UTRSTAT) & kRxReady) != 0)
		uart_read(URXH);
	TRACE("patch loaded (%d commands)\n", (int)commands);
	return B_OK;
}


/*!	What iOS's BlueTool does after the patch: the device's own address (the
	device tree's mac-address-bluetooth0, kept in bcm4357-bt.bdaddr as
	XX:XX:XX:XX:XX:XX, not in the sources), and no UART sleep: this driver
	does not drive BT_WAKE / HOST_WAKE, a sleeping controller would not hear
	the host.
*/
static void
configure_patched()
{
	uint8 reply[16];
	int fd = open_firmware("bcm4357-bt.bdaddr");
	if (fd >= 0) {
		char text[32] = {};
		read(fd, text, sizeof(text) - 1);
		close(fd);
		unsigned int a[6];
		char* next = text;
		int parsed = 0;
		for (; parsed < 6; parsed++) {
			char* end;
			a[parsed] = strtoul(next, &end, 16);
			if (end == next || a[parsed] > 0xff
				|| (parsed < 5 && *end != ':'))
				break;
			next = end + 1;
		}
		if (parsed == 6) {
			// Broadcom Write BD_ADDR, least significant byte first
			uint8 address[6];
			for (int i = 0; i < 6; i++)
				address[i] = a[5 - i];
			ssize_t length = sync_command(0xfc01, address, sizeof(address),
				reply, sizeof(reply));
			TRACE("address %02X:%02X:%02X:%02X:%02X:%02X: %s\n", a[0], a[1],
				a[2], a[3], a[4], a[5],
				length >= 1 && reply[0] == 0 ? "set" : "refused");
		}
	}

	// Broadcom Write Sleep Mode: mode 0 (no sleep), the rest unused
	uint8 sleep[12] = {};
	ssize_t length = sync_command(0xfc27, sleep, sizeof(sleep), reply,
		sizeof(reply));
	if (length < 1 || reply[0] != 0)
		TRACE("Write Sleep Mode refused\n");
}


static status_t
setup_controller()
{
	uint8 reply[16];
	ssize_t length = -1;
	for (int i = 0; i < 5 && length < 1; i++)
		length = sync_command(0x0c03, NULL, 0, reply, sizeof(reply));
	if (length < 1 || reply[0] != 0) {
		TRACE("controller does not answer reset\n");
		return B_ERROR;
	}

	trace_version("ROM");
	if (load_patch() == B_OK) {
		length = -1;
		for (int i = 0; i < 5 && length < 1; i++)
			length = sync_command(0x0c03, NULL, 0, reply, sizeof(reply));
		if (length < 1 || reply[0] != 0) {
			// a failed patch leaves the controller unusable: start over
			TRACE("no answer after the patch, restarting without it\n");
			power(false);
			snooze(50000);
			power(true);
			while ((uart_read(UTRSTAT) & kRxReady) != 0)
				uart_read(URXH);
			length = sync_command(0x0c03, NULL, 0, reply, sizeof(reply));
			if (length < 1 || reply[0] != 0)
				return B_ERROR;
		} else {
			trace_version("patched");
			configure_patched();
		}
	}

	// status, ACL length (2), SCO length, ACL count (2), SCO count (2)
	length = sync_command(0x1005, NULL, 0, reply, sizeof(reply));
	if (length >= 6 && reply[0] == 0) {
		sAclMtu = reply[1] | (reply[2] << 8);
		sAclMax = reply[4] | (reply[5] << 8);
	}
	TRACE("ACL buffers: %d x %u bytes\n", (int)sAclMax, sAclMtu);

	uint8 speed[6] = { 0, 0, (uint8)(kHighBaud & 0xff),
		(uint8)((kHighBaud >> 8) & 0xff), (uint8)((kHighBaud >> 16) & 0xff),
		(uint8)(kHighBaud >> 24) };
	length = sync_command(0xfc18, speed, sizeof(speed), reply, sizeof(reply));
	if (length < 1 || reply[0] != 0) {
		TRACE("controller refused %u baud, staying at 115200\n", kHighBaud);
		return B_OK;
	}
	wait_tx_empty();
	uart_write(UBRDIV, kDivisorHigh);
	snooze(10000);
	while ((uart_read(UTRSTAT) & kRxReady) != 0)
		uart_read(URXH);

	length = sync_command(0x1001, NULL, 0, reply, sizeof(reply));
	if (length >= 1 && reply[0] == 0) {
		TRACE("link at %u baud, flow control on\n", kHighBaud);
		return B_OK;
	}

	TRACE("no answer at %u baud, back to 115200\n", kHighBaud);
	uart_write(UBRDIV, kDivisor115200);
	power(false);
	snooze(50000);
	power(true);
	while ((uart_read(UTRSTAT) & kRxReady) != 0)
		uart_read(URXH);
	length = sync_command(0x0c03, NULL, 0, reply, sizeof(reply));
	return length >= 1 && reply[0] == 0 ? B_OK : B_ERROR;
}


//	#pragma mark - receive


/*!	Reads the H4 stream: a packet type byte, then an HCI event, ACL or SCO
	packet, which goes up to the HCI module whole.
*/
static status_t
rx_thread(void*)
{
	static uint8 packet[4 + 65535];
	size_t have = 0;
	size_t need = 0;
	bt_packet_t type = BT_EVENT;
	int32 headerSize = 0;
	int32 h4Type = -1;

	bigtime_t lastByte = 0;
	while (sRunning) {
		if ((uart_read(UTRSTAT) & kRxReady) == 0) {
			// stay close while a packet comes in, the FIFO is 16 bytes
			if (system_time() - lastByte < 2000)
				spin(10);
			else
				snooze(500);
			continue;
		}
		uint32 errors = uart_read(UERSTAT);
		uint8 byte = uart_read(URXH);
		lastByte = system_time();
		if ((errors & 0xf) != 0) {
			static int32 sErrors = 0;
			if ((++sErrors % 50) == 1)
				TRACE("UART receive error %#" B_PRIx32 " (%d so far)\n",
					errors, (int)sErrors);
		}

		if (h4Type < 0) {
			switch (byte) {
				case 0x04: type = BT_EVENT; headerSize = 2; break;
				case 0x02: type = BT_ACL; headerSize = 4; break;
				case 0x03: type = BT_SCO; headerSize = 3; break;
				default:
					TRACE("stray byte %#x\n", byte);
					continue;
			}
			h4Type = byte;
			have = 0;
			need = headerSize;
			continue;
		}

		packet[have++] = byte;
		if (have == (size_t)headerSize) {
			if (type == BT_EVENT)
				need = headerSize + packet[1];
			else if (type == BT_ACL)
				need = headerSize + (packet[2] | (packet[3] << 8));
			else
				need = headerSize + packet[2];
		}
		if (have == need) {
			if (type == BT_EVENT)
				acl_flow_event(packet, have);
			else if (type == BT_ACL)
				trace_l2cap_signal("rx", packet, have);
			if (sHci != NULL && sHciId >= 0)
				sHci->PostTransportPacket(sHciId, type, packet, have);
			h4Type = -1;
		}
	}
	return B_OK;
}


//	#pragma mark - HCI hooks


static status_t
send_buffer(uint8 h4Type, net_buffer* buffer, bool free)
{
	size_t size = buffer->size;
	uint8* data = (uint8*)malloc(size);
	if (data == NULL)
		return B_NO_MEMORY;
	sBufferModule->read(buffer, 0, data, size);
	if (h4Type == 0x02)
		trace_l2cap_signal("tx", data, size);
	uart_send(h4Type, data, size);
	::free(data);
	if (free)
		sBufferModule->free(buffer);
	return B_OK;
}


static status_t
send_command(hci_id, net_buffer* buffer)
{
	return send_buffer(0x01, buffer, false);
}


static status_t
send_acl(hci_id, net_buffer* buffer)
{
	// wait for a free controller buffer; if none comes, a Number Of
	// Completed Packets event was missed: send anyway
	if (sAclSem >= 0
		&& acquire_sem_etc(sAclSem, 1, B_RELATIVE_TIMEOUT, 500000) != B_OK) {
		static int32 sMissed = 0;
		if ((++sMissed % 20) == 1)
			TRACE("no free ACL buffer for 0.5 s (%d times)\n", (int)sMissed);
	}
	return send_buffer(0x02, buffer, true);
}


static status_t
send_sco(hci_id, net_buffer*)
{
	return B_NOT_SUPPORTED;
}


static bt_hci_transport_hooks sHooks = {
	send_command,
	send_acl,
	send_sco,
	NULL,
	NULL,
	H4
};


//	#pragma mark - device hooks


static status_t
device_open(const char*, uint32, void** cookie)
{
	if (atomic_add(&sOpen, 1) != 0) {
		atomic_add(&sOpen, -1);
		return B_BUSY;
	}

	power(true);

	// 8N1, interrupt/polling mode, FIFOs reset and on, no flow control
	uart_write(ULCON, 3);
	uart_write(UCON, 0x405);
	uart_write(UFCON, 0x7);
	uart_write(UMCON, kAutoFlowControl);
	uart_write(UBRDIV, kDivisor115200);
	sGpio[kUartRtsPin] = (sGpio[kUartRtsPin]
		& ~(kPinPeripheralMask | kPinModeMask)) | kPinPeripheral1;
	while ((uart_read(UTRSTAT) & kRxReady) != 0)
		uart_read(URXH);

	sAclMax = 0;
	sAclMtu = 0;
	status_t status = setup_controller();
	if (status == B_OK)
		status = sHci->RegisterDriver(&sHooks, &sDevice);
	if (status != B_OK) {
		uart_write(UMCON, 0);
		uart_write(UBRDIV, kDivisor115200);
		power(false);
		atomic_add(&sOpen, -1);
		return status;
	}
	sHciId = sDevice->index;
	if (sAclMtu >= 48)
		sDevice->mtu = sAclMtu;
	if (sAclMax > 0)
		sAclSem = create_sem(sAclMax, "apple_bt acl");

	sRunning = true;
	sRxThread = spawn_kernel_thread(rx_thread, "apple_bt rx",
		B_REAL_TIME_DISPLAY_PRIORITY, NULL);
	resume_thread(sRxThread);

	TRACE("controller up, hci id %" B_PRId32 "\n", sHciId);
	*cookie = NULL;
	return B_OK;
}


static status_t
device_close(void*)
{
	sRunning = false;
	status_t result;
	wait_for_thread(sRxThread, &result);
	sRxThread = -1;
	sHci->UnregisterDriver(sHciId);
	sHciId = -1;
	sDevice = NULL;
	if (sAclSem >= 0)
		delete_sem(sAclSem);
	sAclSem = -1;
	uart_write(UMCON, 0);
	uart_write(UBRDIV, kDivisor115200);
	power(false);
	atomic_add(&sOpen, -1);
	return B_OK;
}


static status_t
device_free(void*)
{
	return B_OK;
}


static status_t
device_control(void*, uint32 op, void* buffer, size_t length)
{
	switch (op) {
		case ISSUE_BT_COMMAND:
		{
			if (length == 0 || length > 258)
				return B_BAD_VALUE;
			uint8 command[258];
			if (user_memcpy(command, buffer, length) != B_OK)
				return B_BAD_ADDRESS;
			uart_send(0x01, command, length);
			return B_OK;
		}
		case BT_UP:
			return B_OK;
		case GET_HCI_ID:
			return user_memcpy(buffer, &sHciId, sizeof(hci_id));
		case GET_STATS:
		{
			bt_hci_statistics statistics;
			memset(&statistics, 0, sizeof(statistics));
			return user_memcpy(buffer, &statistics, sizeof(statistics));
		}
	}
	return B_DEV_INVALID_IOCTL;
}


static status_t
device_read(void*, off_t, void*, size_t* length)
{
	*length = 0;
	return B_NOT_ALLOWED;
}


static status_t
device_write(void*, off_t, const void*, size_t* length)
{
	*length = 0;
	return B_NOT_ALLOWED;
}


//	#pragma mark - driver


status_t
init_hardware()
{
	return B_OK;
}


status_t
init_driver()
{
	sUart = map(0, "apple_bt uart", kUartBase);
	sGpio = (volatile uint32*)map(1, "apple_bt gpio", kGpioBase);
	sSpmi = map(2, "apple_bt spmi", kSpmiBase);
	if (sUart == NULL || sGpio == NULL || sSpmi == NULL)
		goto fail;

	if (get_module(BT_HCI_MODULE_NAME, (module_info**)&sHci) != B_OK)
		goto fail;
	if (get_module(NET_BUFFER_MODULE_NAME, (module_info**)&sBufferModule)
			!= B_OK) {
		put_module(BT_HCI_MODULE_NAME);
		goto fail;
	}
	return B_OK;

fail:
	for (int i = 0; i < 3; i++) {
		if (sAreas[i] >= 0)
			delete_area(sAreas[i]);
		sAreas[i] = -1;
	}
	return B_ERROR;
}


void
uninit_driver()
{
	put_module(NET_BUFFER_MODULE_NAME);
	put_module(BT_HCI_MODULE_NAME);
	for (int i = 0; i < 3; i++) {
		if (sAreas[i] >= 0)
			delete_area(sAreas[i]);
		sAreas[i] = -1;
	}
}


const char**
publish_devices()
{
	return kDeviceNames;
}


device_hooks*
find_device(const char*)
{
	static device_hooks hooks = {
		device_open, device_close, device_free, device_control,
		device_read, device_write, NULL, NULL, NULL, NULL
	};
	return &hooks;
}
