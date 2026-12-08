/*
 * RenkuMobileOS: the Bluetooth audio device setting, shared by the
 * bt_a2dp media add-on and the btaudio command.
 *
 * ~/config/settings/bt_audio holds one line, "device XX:XX:XX:XX:XX:XX".
 * Distributed under the terms of the MIT License.
 */
#ifndef BT_AUDIO_DEVICE_H
#define BT_AUDIO_DEVICE_H


#include <FindDirectory.h>
#include <Message.h>
#include <Messenger.h>
#include <Path.h>

#include <stdio.h>
#include <string.h>

#include <bluetooth/bluetooth.h>


namespace BtAudio {


static const char* kServerSignature = "application/x-vnd.Haiku-bluetooth_server";
static const uint32 kMsgAcquireLocalDevice = 'btAd';
static const uint32 kMsgCreateConnection = 'rdCN';
static const uint32 kMsgSimpleRequest = 'btsR';
static const uint32 kMsgGetRemoteDevices = 'btgD';
static const uint16 kEventCommandComplete = 0x0e;
// HCI commands of the controller and baseband group
static const uint16 kOpSetEventMask = (0x03 << 10) | 0x0001;
static const uint16 kOpWriteSimplePairingMode = (0x03 << 10) | 0x0056;
// the default mask plus the Secure Simple Pairing events (IO capability,
// user confirmation and passkey requests, pairing complete)
static const uint64 kEventMask = 0x3dbff807fffbffffULL;


/*!	Sends one HCI command through bluetooth_server and waits a moment for
	its completion.
*/
static inline void
SendCommand(BMessenger& server, int32 hciId, uint16 opcode,
	const uint8* parameters, uint8 length)
{
	uint8 command[3 + 255];
	command[0] = opcode & 0xff;
	command[1] = opcode >> 8;
	command[2] = length;
	memcpy(command + 3, parameters, length);
	BMessage request(kMsgSimpleRequest);
	request.AddInt32("hci_id", hciId);
	request.AddData("raw command", B_ANY_TYPE, command, 3 + length);
	request.AddInt16("eventExpected", kEventCommandComplete);
	request.AddInt16("opcodeExpected", opcode);
	BMessage reply;
	server.SendMessage(&request, &reply, 2000000, 2000000);
}


static inline bool
ParseAddress(const char* text, bdaddr_t& address)
{
	unsigned int b[6];
	if (sscanf(text, "%2x:%2x:%2x:%2x:%2x:%2x", &b[0], &b[1], &b[2], &b[3],
			&b[4], &b[5]) != 6)
		return false;
	// bdaddr_t is little endian: the last printed byte comes first
	for (int i = 0; i < 6; i++)
		address.b[5 - i] = b[i];
	return true;
}


static inline void
FormatAddress(const bdaddr_t& address, char* text, size_t size)
{
	snprintf(text, size, "%02X:%02X:%02X:%02X:%02X:%02X", address.b[5],
		address.b[4], address.b[3], address.b[2], address.b[1], address.b[0]);
}


static inline status_t
SettingsPath(BPath& path)
{
	status_t status = find_directory(B_USER_SETTINGS_DIRECTORY, &path, true);
	if (status == B_OK)
		status = path.Append("bt_audio");
	return status;
}


static inline bool
ReadDevice(bdaddr_t& address)
{
	BPath path;
	if (SettingsPath(path) != B_OK)
		return false;
	FILE* file = fopen(path.Path(), "r");
	if (file == NULL)
		return false;
	char line[128];
	bool found = false;
	while (!found && fgets(line, sizeof(line), file) != NULL) {
		if (strncmp(line, "device ", 7) == 0)
			found = ParseAddress(line + 7, address);
	}
	fclose(file);
	return found;
}


static inline status_t
WriteDevice(const bdaddr_t* address)
{
	BPath path;
	status_t status = SettingsPath(path);
	if (status != B_OK)
		return status;
	if (address == NULL)
		return remove(path.Path()) == 0 ? B_OK : B_ENTRY_NOT_FOUND;
	FILE* file = fopen(path.Path(), "w");
	if (file == NULL)
		return B_ERROR;
	char text[32];
	FormatAddress(*address, text, sizeof(text));
	fprintf(file, "device %s\n", text);
	fclose(file);
	return B_OK;
}


/*!	Asks bluetooth_server for a baseband (ACL) connection to \a address; it
	pairs ("just works") on the way. The connection comes asynchronously.
*/
/*!	Whether bluetooth_server has a link to \a address that is up and
	encrypted: pairing (if any) is done, channels can be opened. Needs
	bluetooth_server's "encrypted" field (RenkuMobileOS patch 0012).
*/
static inline bool
LinkEncrypted(const bdaddr_t& address)
{
	BMessenger server(kServerSignature);
	BMessage acquire(kMsgAcquireLocalDevice);
	BMessage reply;
	int32 hciId;
	if (server.SendMessage(&acquire, &reply, 1000000, 1000000) != B_OK
		|| reply.FindInt32("hci_id", &hciId) != B_OK)
		return false;

	BMessage request(kMsgGetRemoteDevices);
	request.AddInt32("hci_id", hciId);
	BMessage devices;
	if (server.SendMessage(&request, &devices, 1000000, 5000000) != B_OK)
		return false;
	BMessage device;
	for (int32 i = 0; devices.FindMessage("remote", i, &device) == B_OK;
			i++) {
		const void* data;
		ssize_t size;
		if (device.FindData("bdaddr", B_ANY_TYPE, &data, &size) != B_OK
			|| size != sizeof(bdaddr_t)
			|| memcmp(data, &address, sizeof(bdaddr_t)) != 0)
			continue;
		// RemoteDevice::CONNECTED is 0
		return device.GetInt32("conn_state", -1) == 0
			&& device.GetBool("encrypted", false);
	}
	return false;
}


static inline status_t
RequestConnection(const bdaddr_t& address)
{
	BMessenger server(kServerSignature);
	if (!server.IsValid())
		return B_NAME_NOT_FOUND;

	BMessage acquire(kMsgAcquireLocalDevice);
	BMessage reply;
	int32 hciId;
	if (server.SendMessage(&acquire, &reply, 2000000, 2000000) != B_OK
		|| reply.FindInt32("hci_id", &hciId) != B_OK)
		return B_DEV_NOT_READY;

	// Secure Simple Pairing: without it a headset that needs pairing asks
	// for a PIN, which nobody answers. bluetooth_server confirms SSP
	// ("just works") by itself. Harmless when it is on already.
	// The controller only reports the pairing steps when its event mask
	// lets it; the default mask leaves them out.
	uint8 mask[8];
	for (int i = 0; i < 8; i++)
		mask[i] = (uint8)(kEventMask >> (8 * i));
	SendCommand(server, hciId, kOpSetEventMask, mask, sizeof(mask));
	const uint8 enable = 1;
	SendCommand(server, hciId, kOpWriteSimplePairingMode, &enable, 1);

	BMessage request(kMsgCreateConnection);
	request.AddInt32("hci_id", hciId);
	request.AddData("bdaddr", B_ANY_TYPE, &address, sizeof(bdaddr_t));
	request.AddString("name", "");
	request.AddUInt32("record", 0);
	// DM1, DH1, DM3, DH3, DM5, DH5
	request.AddUInt16("packet type", 0xcc18);
	// R2: the longest page train. Headsets in pairing mode often scan
	// less often than R1 assumes, and a page timed out with 1 where the
	// name request (which pages as well) got through.
	request.AddUInt8("pscan_rep_mode", 2);
	request.AddUInt8("pscan_mode", 0);
	request.AddUInt16("clock_offset", 0);
	request.AddUInt8("role_switch", 1);
	return server.SendMessage(&request);
}


}	// namespace BtAudio


#endif	// BT_AUDIO_DEVICE_H
