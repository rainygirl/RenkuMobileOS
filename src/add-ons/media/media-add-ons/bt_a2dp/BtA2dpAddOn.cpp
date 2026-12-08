/*
 * RenkuMobileOS: bt_a2dp.media_addon, one auto-started Bluetooth audio
 * output node.
 * Distributed under the terms of the MIT License.
 */


#include <MediaAddOn.h>
#include <MediaDefs.h>

#include <string.h>

#include "BtA2dpNode.h"


class BtA2dpAddOn : public BMediaAddOn {
public:
	BtA2dpAddOn(image_id image)
		:
		BMediaAddOn(image)
	{
		fFormat.Clear();
		fFormat.type = B_MEDIA_RAW_AUDIO;
		fFormat.u.raw_audio = media_raw_audio_format::wildcard;

		fFlavor.name = (char*)"Bluetooth audio";
		fFlavor.info = (char*)"A2DP (SBC) output to a Bluetooth headset or "
			"speaker";
		fFlavor.kinds = B_BUFFER_CONSUMER | B_PHYSICAL_OUTPUT;
		fFlavor.flavor_flags = 0;
		fFlavor.internal_id = 0;
		fFlavor.possible_count = 1;
		fFlavor.in_format_count = 1;
		fFlavor.in_formats = &fFormat;
		fFlavor.out_format_count = 0;
		fFlavor.out_formats = NULL;
	}

	virtual status_t InitCheck(const char** failureText)
	{
		return B_OK;
	}

	virtual int32 CountFlavors()
	{
		return 1;
	}

	virtual status_t GetFlavorAt(int32 n, const flavor_info** info)
	{
		if (n != 0)
			return B_BAD_INDEX;
		*info = &fFlavor;
		return B_OK;
	}

	virtual BMediaNode* InstantiateNodeFor(const flavor_info* info,
		BMessage* config, status_t* error)
	{
		// one sink, one stream: a second node would fight over it
		if (BtA2dpNode::Instances() > 0) {
			*error = B_BUSY;
			return NULL;
		}
		*error = B_OK;
		return new BtA2dpNode(this);
	}

	virtual status_t GetConfigurationFor(BMediaNode* node, BMessage* message)
	{
		return B_OK;
	}

	virtual bool WantsAutoStart()
	{
		return true;
	}

	virtual status_t AutoStart(int index, BMediaNode** node,
		int32* internalID, bool* hasMore)
	{
		*hasMore = false;
		if (index != 0 || BtA2dpNode::Instances() > 0)
			return B_BAD_INDEX;
		*node = new BtA2dpNode(this);
		*internalID = 0;
		return B_OK;
	}

private:
	media_format	fFormat;
	flavor_info		fFlavor;
};


extern "C" BMediaAddOn*
make_media_addon(image_id image)
{
	return new BtA2dpAddOn(image);
}
