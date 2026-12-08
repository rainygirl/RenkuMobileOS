/*
 * RenkuMobileOS: renku_supplicant, a stand-in for wpa_supplicant.
 *
 * net_server (and "ifconfig DEVICE join", and the Wi-Fi screen) hand every
 * join to the app with wpa_supplicant's signature. The iPhone X's BCM4357
 * does the WPA/WPA2 handshake in its firmware, so this app only passes the
 * network name and passphrase on to the driver (IEEE80211_IOC_HAIKU_JOIN,
 * key flagged as a passphrase), and leaves with an MLME disassociation.
 *
 * It also keeps Wi-Fi connected: every 10 seconds, a wireless device without
 * a link is scanned and joined to the first network of
 * ~/config/settings/network/wireless_networks that is in range; one with a
 * link but no IPv4 address 15 seconds later gets DHCP restarted.
 */


#include <Application.h>
#include <MessageRunner.h>
#include <NetworkDevice.h>
#include <NetworkInterface.h>
#include <NetworkRoster.h>
#include <NetworkSettings.h>
#include <String.h>

#include <errno.h>
#include <net/if.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/sockio.h>
#include <unistd.h>

#include <WPASupplicant.h>

#include <compat/sys/cdefs.h>
#include <compat/sys/ioccom.h>
#include <net80211/ieee80211_ioctl.h>


// brcmfmac: the key in ieee80211_haiku_join_req is a passphrase, not a PMK
static const uint32 kKeyIsPassphrase = 0x80000000;

static const uint32 kMsgCheck = 'chck';
static const bigtime_t kCheckInterval = 10000000;
static const bigtime_t kJoinRetry = 30000000;
static const bigtime_t kDhcpWait = 15000000;


static status_t
set_80211(const char* device, int32 type, void* data, int32 length,
	int32 value = 0)
{
	int socket = ::socket(AF_INET, SOCK_DGRAM, 0);
	if (socket < 0)
		return errno;

	struct ieee80211req request;
	memset(&request, 0, sizeof(request));
	strlcpy(request.i_name, device, IF_NAMESIZE);
	request.i_type = type;
	request.i_val = value;
	request.i_len = length;
	request.i_data = data;

	status_t status = B_OK;
	if (ioctl(socket, SIOCS80211, &request, sizeof(request)) < 0)
		status = errno;
	close(socket);
	return status;
}


/*!	Joins \a name; \a mode is a B_NETWORK_AUTHENTICATION_* value, or -1 to
	take the one the last scan found.
*/
static status_t
join_network(const char* device, const char* name, const char* password,
	int32 mode)
{
	if (mode < 0) {
		wireless_network network;
		if (BNetworkDevice(device).GetNetwork(name, network) == B_OK)
			mode = network.authentication_mode;
		else {
			mode = password[0] != '\0' ? B_NETWORK_AUTHENTICATION_WPA2
				: B_NETWORK_AUTHENTICATION_NONE;
		}
	}

	size_t nameLength = strlen(name);
	size_t keyLength = mode == B_NETWORK_AUTHENTICATION_NONE
		? 0 : strlen(password);
	if (nameLength == 0 || nameLength > IEEE80211_NWID_LEN || keyLength > 64)
		return B_BAD_VALUE;

	size_t size = sizeof(ieee80211_haiku_join_req) + keyLength;
	ieee80211_haiku_join_req* join
		= (ieee80211_haiku_join_req*)calloc(1, size);
	if (join == NULL)
		return B_NO_MEMORY;
	memcpy(join->i_nwid, name, nameLength);
	join->i_nwid_len = nameLength;
	join->i_authentication_mode = mode;
	join->i_key_mode = kKeyIsPassphrase;
	join->i_key_len = keyLength;
	memcpy(join->i_key, password, keyLength);

	status_t status = set_80211(device, IEEE80211_IOC_HAIKU_JOIN, join, size);
	memset(join, 0, size);
	free(join);

	printf("renku_supplicant: join \"%s\" on %s: %s\n", name, device,
		strerror(status));
	return status;
}


static bool
has_ipv4_address(BNetworkInterface& interface)
{
	int32 count = interface.CountAddresses();
	for (int32 i = 0; i < count; i++) {
		BNetworkInterfaceAddress address;
		if (interface.GetAddressAt(i, address) == B_OK
			&& address.Address().Family() == AF_INET
			&& !address.Address().IsEmpty())
			return true;
	}
	return false;
}


class Supplicant : public BApplication {
public:
	Supplicant()
		:
		BApplication(kWPASupplicantSignature),
		fRunner(NULL),
		fLastJoin(0),
		fLinkSince(0),
		fDhcpKicked(false)
	{
	}

	virtual void ReadyToRun()
	{
		BMessage check(kMsgCheck);
		fRunner = new BMessageRunner(this, &check, kCheckInterval);
		PostMessage(kMsgCheck);
	}

	virtual void MessageReceived(BMessage* message)
	{
		switch (message->what) {
			case kMsgWPAJoinNetwork:
			{
				const char* device;
				const char* name;
				status_t status = B_BAD_VALUE;
				if (message->FindString("device", &device) == B_OK
					&& message->FindString("name", &name) == B_OK) {
					uint32 mode;
					if (_AlreadyOn(device, name)) {
						_Reply(message, B_OK);
						break;
					}
					status = join_network(device, name,
						message->GetString("password", ""),
						message->FindUInt32("authentication", &mode) == B_OK
							? (int32)mode : -1);
					fLastJoin = system_time();
					fJoinName = name;
				}
				_Reply(message, status);
				break;
			}
			case kMsgWPALeaveNetwork:
				_Leave(message);
				break;
			case kMsgWPAStartWatching:
			case kMsgWPAStopWatching:
				break;
			case kMsgCheck:
				_Check();
				break;
			default:
				BApplication::MessageReceived(message);
		}
	}

private:
	/*!	Whether \a device is on, or still joining (the last 30 seconds),
		network \a name: net_server asks again after every scan.
	*/
	bool _AlreadyOn(const char* device, const char* name)
	{
		BNetworkDevice networkDevice(device);
		uint32 cookie = 0;
		wireless_network network;
		if (networkDevice.GetNextAssociatedNetwork(cookie, network) == B_OK)
			return strcmp(network.name, name) == 0;
		return fJoinName == name && system_time() - fLastJoin < kJoinRetry;
	}

	void _Check()
	{
		BNetworkRoster& roster = BNetworkRoster::Default();
		BNetworkInterface interface;
		uint32 cookie = 0;
		while (roster.GetNextInterface(&cookie, interface) == B_OK) {
			BNetworkDevice device(interface.Name());
			if (!device.IsWireless())
				continue;

			if (device.HasLink()) {
				if (fLinkSince == 0) {
					fLinkSince = system_time();
					fDhcpKicked = false;
				}
				if (!fDhcpKicked && !has_ipv4_address(interface)
					&& system_time() - fLinkSince > kDhcpWait) {
					printf("renku_supplicant: no address on %s, restarting "
						"DHCP\n", interface.Name());
					interface.AutoConfigure(AF_INET);
					fDhcpKicked = true;
				}
				continue;
			}

			fLinkSince = 0;
			if (system_time() - fLastJoin < kJoinRetry)
				continue;
			_AutoJoin(interface.Name(), device);
		}
	}

	void _AutoJoin(const char* deviceName, BNetworkDevice& device)
	{
		BNetworkKit::BNetworkSettings settings;
		BMessage network;
		uint32 cookie = 0;
		if (settings.GetNextNetwork(cookie, network) != B_OK) {
			printf("renku_supplicant: no configured network\n");
			return;	// nothing configured: don't scan for nothing
		}

		status_t status = device.Scan(true, true);
		printf("renku_supplicant: %s has no link, scan: %s\n", deviceName,
			strerror(status));
		cookie = 0;
		while (settings.GetNextNetwork(cookie, network) == B_OK) {
			const char* name = network.GetString("name", NULL);
			wireless_network found;
			if (name == NULL || device.GetNetwork(name, found) != B_OK) {
				printf("renku_supplicant: \"%s\" not in range\n",
					name != NULL ? name : "");
				continue;
			}
			fLastJoin = system_time();
			fJoinName = name;
			if (join_network(deviceName, name,
					network.GetString("password", ""),
					found.authentication_mode) == B_OK)
				return;
		}
	}

	void _Leave(BMessage* message)
	{
		const char* device;
		if (message->FindString("device", &device) != B_OK) {
			_Reply(message, B_BAD_VALUE);
			return;
		}
		ieee80211req_mlme mlme;
		memset(&mlme, 0, sizeof(mlme));
		mlme.im_op = IEEE80211_MLME_DISASSOC;
		mlme.im_reason = message->GetInt32("reason",
			IEEE80211_REASON_AUTH_LEAVE);
		// don't rejoin right away
		fLastJoin = system_time() + 10 * kJoinRetry;
		_Reply(message, set_80211(device, IEEE80211_IOC_MLME, &mlme,
			sizeof(mlme)));
	}

	void _Reply(BMessage* message, status_t status)
	{
		if (!message->IsSourceWaiting())
			return;
		BMessage reply(B_REPLY);
		reply.AddInt32("status", status);
		message->SendReply(&reply);
	}

	BMessageRunner*	fRunner;
	bigtime_t		fLastJoin;
	bigtime_t		fLinkSince;
	bool			fDhcpKicked;
	BString			fJoinName;
};


int
main()
{
	setvbuf(stdout, NULL, _IOLBF, 0);
	Supplicant app;
	app.Run();
	return 0;
}
