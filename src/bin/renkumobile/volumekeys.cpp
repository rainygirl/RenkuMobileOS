/*
 * volumekeys: the side volume buttons change the audio mixer's master gain;
 * a press of the side (power) button goes to RenkuShell, which turns the
 * screen off and on.
 *
 * iPhone X (D221): both buttons are plain AP GPIO inputs (block 0x233100000,
 * one word per pin, bit 0 the level), read here through /dev/misc/rmos_mmio.
 * The side button is pin 0x3a and volume down pin 0x3b (as iBoot reads
 * them), volume up pin 0x26 (found on the device: the ADT's volup pin 0x30
 * is a prototype leftover); all three read low while pressed. The mixer's
 * master gain applies to every output, the speaker and Bluetooth alike.
 *
 * Each change shows the level for a moment in a slim bar on the left edge,
 * next to the buttons, as iOS does.
 */
#include <Application.h>
#include <MessageRunner.h>
#include <Window.h>
#include <MediaRoster.h>
#include <ParameterWeb.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <syslog.h>
#include <unistd.h>

#include "RenkuMobileUI.h"
#include "rmos_mmio.h"

using namespace renku;


static const uint64 kVolumeUp = 0x233100098ULL;		// pin 0x26, low pressed
static const uint64 kVolumeDown = 0x2331000ecULL;	// pin 0x3b, low pressed
static const uint64 kSideButton = 0x2331000e8ULL;	// pin 0x3a, low pressed

// RenkuShell (src/apps/renkushell) turns the screen off and on
static const char* kShellSignature = "application/x-vnd.RenkuMobile-Shell";
static const uint32 kMsgPowerButton = 'rmPB';

static const float kStep = 3;			// dB per press
static const float kMaxGain = 0;		// no boost: louder only clips
static const bigtime_t kPoll = 20000;
static const bigtime_t kRepeatDelay = 300000;
static const bigtime_t kRepeat = 80000;

static const bigtime_t kShowTime = 1500000;
static const uint32 kMsgLevel = 'vkLv';
static const uint32 kMsgHide = 'vkHd';
static const uint32 kMsgSlide = 'vkSl';
static const bigtime_t kSlideFrame = 16000;

static const int32 kMasterGain = (0 << 16) | 0x8;
	// AudioMixer's PARAM_GAIN(0): the master output gain


static bool
read_pin(int fd, uint64 address, bool* level)
{
	rmos_mmio_args args = { address, 0 };
	if (ioctl(fd, RMOS_MMIO_READ32, &args, sizeof(args)) != 0)
		return false;
	*level = (args.value & 1) != 0;
	return true;
}


/*!	Changes the master gain by \a delta dB; returns the new level from 0
	(the gain's minimum) to 1 (kMaxGain), or -1 if there is no mixer.
*/
static float
change_volume(float delta)
{
	float level = -1;
	BMediaRoster* roster = BMediaRoster::Roster();
	media_node mixer;
	if (roster == NULL || roster->GetAudioMixer(&mixer) != B_OK) {
		syslog(LOG_ERR, "volumekeys: no audio mixer\n");
		return -1;
	}

	BParameterWeb* web = NULL;
	bool found = false;
	status_t status = roster->GetParameterWebFor(mixer, &web);
	if (status == B_OK) {
		for (int32 i = 0; i < web->CountParameters(); i++) {
			BParameter* parameter = web->ParameterAt(i);
			if (parameter->ID() != kMasterGain
				|| parameter->Type() != BParameter::B_CONTINUOUS_PARAMETER)
				continue;
			BContinuousParameter* gain = (BContinuousParameter*)parameter;
			float values[8];
			size_t size = sizeof(values);
			bigtime_t when;
			found = true;
			status = gain->GetValue(values, &size, &when);
			if (status != B_OK)
				break;
			float before = values[0];
			float high = gain->MaxValue() < kMaxGain
				? gain->MaxValue() : kMaxGain;
			for (size_t c = 0; c < size / sizeof(float); c++) {
				values[c] += delta;
				if (values[c] > high)
					values[c] = high;
				if (values[c] < gain->MinValue())
					values[c] = gain->MinValue();
			}
			status = gain->SetValue(values, size, 0);
			if (high > gain->MinValue()) {
				level = (values[0] - gain->MinValue())
					/ (high - gain->MinValue());
			}
			syslog(LOG_INFO, "volumekeys: master gain %.1f -> %.1f dB (%s)\n",
				before, values[0], strerror(status));
			break;
		}
	}
	if (status != B_OK || !found) {
		syslog(LOG_ERR, "volumekeys: no master gain (%s)\n",
			strerror(status));
	}
	delete web;
	roster->ReleaseNode(mixer);
	return level;
}


/*!	The level: a sunken BeOS track filled with be-yellow from the bottom,
	the speaker icon under it, on a raised panel without rounding. The fill
	glides to a new level (a few frames easing out) instead of jumping.
*/
class LevelView : public BView {
public:
	LevelView(BRect frame)
		:
		BView(frame, "level", B_FOLLOW_ALL, B_WILL_DRAW | B_PULSE_NEEDED),
		fLevel(0),
		fTarget(0)
	{
		// Draw() paints every pixel: no erase, no flicker while gliding
		SetViewColor(B_TRANSPARENT_COLOR);
	}

	void SetLevel(float level, bool glide)
	{
		fTarget = std::min(1.0f, std::max(0.0f, level));
		if (!glide)
			fLevel = fTarget;
		Invalidate();
		if (fLevel != fTarget)
			Window()->SetPulseRate(kFrame);
	}

	void Pulse()
	{
		float distance = fTarget - fLevel;
		if (fabsf(distance) < 0.002f) {
			fLevel = fTarget;
			Window()->SetPulseRate(0);
		} else
			fLevel += distance * 0.5f;
		Invalidate();
	}

	void Draw(BRect)
	{
		float unit = Unit();
		BRect bounds = Bounds();
		SetHighColor(kRaised);
		FillRect(bounds);
		StrokeBevel(this, bounds);

		float pad = 8 * unit;
		float iconSize = 20 * unit;
		BRect track(bounds.left + pad, bounds.top + pad, bounds.right - pad,
			bounds.bottom - pad - iconSize - pad);
		SetHighColor(kSunken);
		FillRect(track);
		BRect fill = track;
		fill.top = floorf(track.bottom - (track.Height() + 1) * fLevel + 1);
		if (fLevel > 0) {
			SetHighColor(kYellow);
			FillRect(fill);
		}
		StrokeBevel(this, track, true);

		SetHighColor(kInk);
		DrawIcon(this, kIconSound, BPoint((bounds.left + bounds.right) / 2,
			bounds.bottom - pad - iconSize / 2), 20);
	}

private:
	static const bigtime_t kFrame = 16000;

	float fLevel;		// what is drawn
	float fTarget;		// where it is going
};


/*!	Floats over everything on all workspaces and never takes the focus.
	Slides in from beyond the left edge on a change and slides back out
	kShowTime after the last one (easing out, one frame per kSlideFrame).
*/
class LevelWindow : public BWindow {
public:
	LevelWindow()
		:
		BWindow(_Frame(), "Volume", B_NO_BORDER_WINDOW_LOOK,
			B_FLOATING_ALL_WINDOW_FEEL, B_NOT_MOVABLE | B_NOT_RESIZABLE
				| B_NOT_CLOSABLE | B_NOT_ZOOMABLE | B_NOT_MINIMIZABLE
				| B_AVOID_FOCUS, B_ALL_WORKSPACES),
		fHideRunner(NULL),
		fSlideRunner(NULL),
		fShown(false),
		fIn(false)
	{
		fView = new LevelView(Bounds());
		AddChild(fView);
		fInLeft = Frame().left;
		fOutLeft = -Frame().Width() - 1;
		MoveTo(fOutLeft, Frame().top);
		Hide();
		Show();
			// runs the looper while staying hidden
	}

	void MessageReceived(BMessage* message)
	{
		switch (message->what) {
			case kMsgLevel:
			{
				float level;
				if (message->FindFloat("level", &level) != B_OK)
					break;
				// glides from where it was last shown, only the very first
				// appearance starts at the level
				fView->SetLevel(level, fShown);
				fShown = true;
				if (IsHidden())
					Show();
				_Slide(true);
				delete fHideRunner;
				BMessage hide(kMsgHide);
				fHideRunner = new BMessageRunner(BMessenger(this), &hide,
					kShowTime, 1);
				break;
			}
			case kMsgHide:
				delete fHideRunner;
				fHideRunner = NULL;
				_Slide(false);
				break;
			case kMsgSlide:
			{
				float target = fIn ? fInLeft : fOutLeft;
				float left = Frame().left;
				float distance = target - left;
				if (fabsf(distance) < 1) {
					MoveTo(target, Frame().top);
					delete fSlideRunner;
					fSlideRunner = NULL;
					if (!fIn && !IsHidden())
						Hide();
					break;
				}
				// ease out, but always at least a pixel
				float step = distance * 0.35f;
				if (fabsf(step) < 1)
					step = distance > 0 ? 1 : -1;
				MoveTo(floorf(left + step + 0.5f), Frame().top);
				break;
			}
			default:
				BWindow::MessageReceived(message);
		}
	}

private:
	void _Slide(bool in)
	{
		fIn = in;
		if (fSlideRunner != NULL)
			return;
		BMessage slide(kMsgSlide);
		fSlideRunner = new BMessageRunner(BMessenger(this), &slide,
			kSlideFrame);
	}

	// beside the volume buttons: the left edge, a fifth of the way down
	static BRect _Frame()
	{
		float unit = Unit();
		float top = floorf(BScreen().Frame().Height() * 0.2f);
		return BRect(6 * unit, top, 6 * unit + 36 * unit - 1,
			top + 160 * unit - 1);
	}

	LevelView* fView;
	BMessageRunner* fHideRunner;
	BMessageRunner* fSlideRunner;
	float fInLeft;
	float fOutLeft;
	bool fShown;
	bool fIn;		// sliding (or slid) in
};


static BMessenger sLevelWindow;


static void
step_volume(float delta)
{
	float level = change_volume(delta);
	if (level < 0)
		return;
	BMessage message(kMsgLevel);
	message.AddFloat("level", level);
	sLevelWindow.SendMessage(&message);
}


static int32
poll_buttons(void*)
{
	int fd = open("/dev/misc/rmos_mmio", O_RDWR);
	if (fd < 0) {
		perror("/dev/misc/rmos_mmio");
		be_app->PostMessage(B_QUIT_REQUESTED);
		return 1;
	}

	syslog(LOG_INFO, "volumekeys: watching the volume buttons\n");
	int direction = 0;
	bigtime_t next = 0;
	bool sideDown = false;
	while (true) {
		bool up, down, side;
		if (!read_pin(fd, kVolumeUp, &up) || !read_pin(fd, kVolumeDown, &down)
			|| !read_pin(fd, kSideButton, &side))
			break;

		// the side button: each press goes to the shell
		if (!side != sideDown) {
			sideDown = !side;
			if (sideDown)
				BMessenger(kShellSignature).SendMessage(kMsgPowerButton);
		}

		// both buttons pull their pin low while pressed
		int pressed = !down ? -1 : (!up ? 1 : 0);

		bigtime_t now = system_time();
		if (pressed != direction) {
			direction = pressed;
			if (pressed != 0) {
				step_volume(pressed * kStep);
				next = now + kRepeatDelay;
			}
		} else if (pressed != 0 && now >= next) {
			step_volume(pressed * kStep);
			next = now + kRepeat;
		}
		snooze(kPoll);
	}
	close(fd);
	be_app->PostMessage(B_QUIT_REQUESTED);
	return 1;
}


int
main()
{
	BApplication app("application/x-vnd.renku-volumekeys");
	LevelWindow* window = new LevelWindow();
	sLevelWindow = BMessenger(window);
	thread_id thread = spawn_thread(poll_buttons, "volume buttons",
		B_DISPLAY_PRIORITY, NULL);
	if (thread < 0)
		return 1;
	resume_thread(thread);
	app.Run();
	return 0;
}
