/*
 * RenkuMobileOS: the quick settings shade. A pull down from the status bar
 * (the renku_gestures input filter sees it) slides it down over whatever
 * runs: a row of toggles, the brightness and volume sliders and the
 * notifications, under the status bar. A pull up, the grabber, or a touch elsewhere puts it
 * away. Design system: components/QuickSettings.
 * Distributed under the terms of the MIT License.
 */


#include "RenkuShell.h"
#include "RenkuMobileUI.h"

#include <Bitmap.h>
#include <MediaRoster.h>
#include <MessageQueue.h>
#include <MessageRunner.h>
#include <ParameterWeb.h>
#include <Roster.h>
#include <Screen.h>

#include <algorithm>
#include <math.h>
#include <string.h>
#include <syslog.h>
#include <vector>

using renku::Unit;
using renku::SafeTop;
using renku::SectionHeight;
using renku::RowHeight;


static const uint32 kMsgSlide = 'shSl';
static const bigtime_t kSlideFrame = 16000;
static const bigtime_t kSlideTime = 240000;
static const bigtime_t kCloseTime = 300000;

static const int32 kMasterMute = (0 << 16) | 0x7;	// AudioMixer PARAM_MUTE(0)
static const int32 kMasterGain = (0 << 16) | 0x8;	// AudioMixer PARAM_GAIN(0)
static const float kMaxGain = 0;	// as volumekeys: no boost

static const char* kRadioSignature = "application/x-vnd.RWorldRadio";

enum {
	kTileWifi = 0,
	kTileBluetooth,
	kTileSilent,
	kTilePointer,
	kTileCount
};


//	#pragma mark - the mixer


/*!	Finds the mixer's master parameter \a id; the caller deletes \a web. */
static BParameter*
MasterParameter(int32 id, BParameterWeb** web)
{
	*web = NULL;
	BMediaRoster* roster = BMediaRoster::Roster();
	media_node mixer;
	if (roster == NULL || roster->GetAudioMixer(&mixer) != B_OK)
		return NULL;
	status_t status = roster->GetParameterWebFor(mixer, web);
	roster->ReleaseNode(mixer);
	if (status != B_OK)
		return NULL;
	for (int32 i = 0; i < (*web)->CountParameters(); i++) {
		BParameter* parameter = (*web)->ParameterAt(i);
		if (parameter->ID() == id)
			return parameter;
	}
	return NULL;
}


/*!	The master gain from 0 (its minimum) to 1 (kMaxGain), or -1. */
static float
VolumeLevel()
{
	BParameterWeb* web;
	BContinuousParameter* gain
		= dynamic_cast<BContinuousParameter*>(MasterParameter(kMasterGain,
			&web));
	float level = -1;
	float values[8];
	size_t size = sizeof(values);
	bigtime_t when;
	if (gain != NULL && gain->GetValue(values, &size, &when) == B_OK) {
		float high = std::min(gain->MaxValue(), kMaxGain);
		if (high > gain->MinValue()) {
			level = std::min(1.0f, std::max(0.0f,
				(values[0] - gain->MinValue()) / (high - gain->MinValue())));
		}
	}
	delete web;
	return level;
}


static void
SetVolumeLevel(float level)
{
	BParameterWeb* web;
	BContinuousParameter* gain
		= dynamic_cast<BContinuousParameter*>(MasterParameter(kMasterGain,
			&web));
	float values[8];
	size_t size = sizeof(values);
	bigtime_t when;
	if (gain != NULL && gain->GetValue(values, &size, &when) == B_OK) {
		float high = std::min(gain->MaxValue(), kMaxGain);
		float value = gain->MinValue() + (high - gain->MinValue()) * level;
		for (size_t c = 0; c < size / sizeof(float); c++)
			values[c] = value;
		gain->SetValue(values, size, 0);
	}
	delete web;
}


static bool
Silent()
{
	BParameterWeb* web;
	BDiscreteParameter* mute
		= dynamic_cast<BDiscreteParameter*>(MasterParameter(kMasterMute,
			&web));
	int32 value = 0;
	size_t size = sizeof(value);
	bigtime_t when;
	if (mute == NULL || mute->GetValue(&value, &size, &when) != B_OK)
		value = 0;
	delete web;
	return value != 0;
}


static void
SetSilent(bool silent)
{
	BParameterWeb* web;
	BDiscreteParameter* mute
		= dynamic_cast<BDiscreteParameter*>(MasterParameter(kMasterMute,
			&web));
	int32 value = silent ? 1 : 0;
	if (mute != NULL)
		mute->SetValue(&value, sizeof(value), 0);
	delete web;
}


//	#pragma mark - ShadeView


/*!	The status bar, then the panel: toggles in a grid without gaps, the
	volume slider, NOTIFICATIONS and their rows, the grabber at the bottom.
	It tracks the finger itself: a tile or row shows pressed while touched,
	the slider follows the finger, a pull up closes.
*/
class ShadeView : public BView {
public:
	ShadeView(BRect frame)
		:
		BView(frame, "shade", B_FOLLOW_ALL, B_WILL_DRAW),
		fTracking(false),
		fShownAt(system_time()),
		fSliding(false),
		fWifiBars(0),
		fVolume(-1),
		fBrightness(-1),
		fSlider(-1),
		fSilent(false),
		fCache(NULL),
		fCacheView(NULL)
	{
		SetViewColor(B_TRANSPARENT_COLOR);
		Refresh();
	}

	static float PanelHeight(int notifications)
	{
		float unit = Unit();
		return floorf(StatusHeight() + 16 * unit + _TileHeight() + 116 * unit
			+ SectionHeight() + std::max(1, notifications)
				* RowHeight(true) + 28 * unit);
	}

	static float StatusHeight()
	{
		return std::max(floorf(44 * Unit()), SafeTop());
	}

	int CountNotifications() const { return (int)fNotes.size(); }

	/*!	Reads the state: Wi-Fi, Bluetooth, the mixer, and what is going on
		(the notifications: what the system keeps doing for you).
	*/
	void Refresh()
	{
		BString deviceName;
		fWireless = CurrentWirelessName(&deviceName, &fWifiBars);
		fVolume = VolumeLevel();
		fBrightness = ScreenBrightness();
		fSilent = Silent();

		fNotes.clear();
		Note note;
		if (fWireless.Length() > 0) {
			note.icon = renku::kIconWifi;
			note.color = renku::kBlue;
			note.title = "Wi-Fi";
			note.detail.SetToFormat("%s - %s", fWireless.String(),
				CurrentAddress().String());
			fNotes.push_back(note);
		}
		if (BluetoothOn()) {
			note.icon = renku::kIconBluetooth;
			note.color = renku::kNavy;
			note.title = "Bluetooth";
			note.detail = "On";
			fNotes.push_back(note);
		}
		if (be_roster->IsRunning(kRadioSignature)) {
			note.icon = renku::kIconRadio;
			note.color = renku::kYellow;
			note.title = "RWorldRadio";
			note.detail = fSilent ? "Running - silent" : "Running";
			fNotes.push_back(note);
		}
		// painting the whole shade again takes a while: only on a change
		BString state;
		state.SetToFormat("%s %d %g %g %d %d %d", fWireless.String(),
			fWifiBars, fVolume, fBrightness, fSilent, BluetoothOn(),
			PointerShown());
		for (size_t i = 0; i < fNotes.size(); i++)
			state << "|" << fNotes[i].title << fNotes[i].detail;
		if (state == fState)
			return;
		fState = state;
		_Changed();
	}

	void AttachedToWindow()
	{
		// a picture of the shade that app_server draws itself wherever the
		// window shows more of it (as it slides and follows a finger): drawn
		// here, uncovered parts waited for this thread and came all at once
		fCache = new BBitmap(Bounds(), B_RGB32, true);
		fCacheView = new BView(Bounds(), "cache", B_FOLLOW_NONE, 0);
		fCache->AddChild(fCacheView);
		_Changed();
		SetViewBitmap(fCache, B_FOLLOW_TOP | B_FOLLOW_LEFT, 0);
	}

	void DetachedFromWindow()
	{
		ClearViewBitmap();
		delete fCache;
		fCache = NULL;
	}

	//!	Paints the picture again, then shows it.
	void _Changed()
	{
		if (fCache != NULL && fCache->Lock()) {
			_Paint(fCacheView);
			fCacheView->Sync();
			fCache->Unlock();
		}
		Invalidate();
	}

	//!	Draws the shade into v: the view itself shows a picture of it.
	void _Paint(BView* v)
	{
		float unit = Unit();
		BRect bounds = Bounds();

		// the status bar, as everywhere
		BRect status(bounds.left, bounds.top, bounds.right,
			bounds.top + StatusHeight() - 1);
		v->SetHighColor(renku::kBar);
		v->FillRect(status);
		renku::DrawStatusBar(v, status, fWifiBars, BluetoothOn());

		// the panel
		BRect panel(bounds.left, status.bottom + 1, bounds.right,
			bounds.bottom);
		v->SetHighColor(renku::kSurface);
		v->FillRect(panel);

		static const renku::Icon kIcons[kTileCount] = { renku::kIconWifi,
			renku::kIconBluetooth, renku::kIconSound, renku::kIconPointer };
		static const char* kLabels[kTileCount] = { "Wi-Fi", "Bluetooth",
			"Silent", "Pointer" };
		bool on[kTileCount] = { fWireless.Length() > 0, BluetoothOn(),
			fSilent, PointerShown() };
		for (int i = 0; i < kTileCount; i++) {
			BRect tile = _Tile(i);
			renku::DrawQuickTile(v, tile, kIcons[i], kLabels[i], on[i],
				_Pressed(tile));
		}

		if (fBrightness >= 0) {
			renku::DrawSlider(v, _Slider(kSliderBrightness), fBrightness,
				renku::kIconBrightness);
		}
		if (fVolume >= 0)
			renku::DrawSlider(v, _Slider(kSliderVolume), fVolume,
				renku::kIconSound);

		BRect last = _Slider(kSliderVolume);
		BRect section(bounds.left, last.bottom + 12 * unit,
			bounds.right, last.bottom + 12 * unit + SectionHeight() - 1);
		renku::DrawSection(v, section, "Notifications");
		float top = section.bottom + 1;
		if (fNotes.empty()) {
			v->SetHighColor(renku::kMuted);
			renku::SetFont(v, 15);
			renku::DrawText(v, "No notifications", BRect(16 * unit, top,
				bounds.right - 16 * unit, top + RowHeight(true) - 1));
		}
		for (size_t i = 0; i < fNotes.size(); i++) {
			BRect frame(bounds.left, top, bounds.right,
				top + RowHeight(true) - 1);
			renku::Row row;
			row.title = fNotes[i].title.String();
			row.subtitle = fNotes[i].detail.String();
			row.icon = fNotes[i].icon;
			row.iconColor = fNotes[i].color;
			row.iconLevel = fWifiBars;
			row.first = i == 0;
			row.pressed = _Pressed(frame);
			renku::DrawRow(v, frame, row);
			top = frame.bottom + 1;
		}

		// the edge and the grabber
		renku::DrawGrabber(v, bounds.Width() / 2,
			bounds.bottom - 14 * unit);
		// a raised edge (light over dark, as a BeOS frame), so the sheet
		// stands apart from the dimmed screen under it
		float edge = std::max(2.0f, floorf(unit));
		v->SetHighColor(tint_color(renku::kSurface, B_LIGHTEN_2_TINT));
		v->FillRect(BRect(bounds.left, bounds.bottom - 2 * edge + 1,
			bounds.right, bounds.bottom - edge));
		v->SetHighColor(0, 0, 0);
		v->FillRect(BRect(bounds.left, bounds.bottom - edge + 1, bounds.right,
			bounds.bottom));
	}

	void MouseDown(BPoint where)
	{
		// the finger that pulled the shade down may still touch it as it
		// arrives: no taps while it slides in
		if (system_time() - fShownAt < kSlideTime + 160000)
			return;
		SetMouseEventMask(B_POINTER_EVENTS, B_NO_POINTER_HISTORY);
		fTracking = true;
		fDown = where;
		fNow = where;
		fSlider = -1;
		if (fBrightness >= 0 && _Slider(kSliderBrightness)
				.InsetByCopy(0, -6 * Unit()).Contains(where))
			fSlider = kSliderBrightness;
		else if (fVolume >= 0 && _Slider(kSliderVolume)
				.InsetByCopy(0, -6 * Unit()).Contains(where))
			fSlider = kSliderVolume;
		fSliding = fSlider >= 0;
		if (fSliding)
			_Slide(where);
		_Changed();
	}

	void MouseMoved(BPoint where, uint32, const BMessage*)
	{
		if (!fTracking)
			return;
		fNow = where;
		if (fSliding)
			_Slide(where);
		_Changed();
	}

	void MouseUp(BPoint where)
	{
		if (!fTracking)
			return;
		fTracking = false;
		bool moved = fabsf(where.y - fDown.y) > 12 * Unit();
		_Changed();
		if (fSliding) {
			fSliding = false;
			return;
		}
		if (fDown.y - where.y > 40 * Unit()
			|| where.y > Bounds().bottom - 32 * Unit()) {
			// pulled up, or the grabber
			Window()->PostMessage(B_QUIT_REQUESTED);
			return;
		}
		if (moved)
			return;
		for (int i = 0; i < kTileCount; i++) {
			if (_Tile(i).Contains(where)) {
				_Toggle(i);
				return;
			}
		}
	}

private:
	struct Note {
		renku::Icon	icon;
		rgb_color	color;
		BString		title;
		BString		detail;
	};

	static float _TileHeight() { return floorf(80 * Unit()); }

	BRect _Tile(int i) const
	{
		// the grid shares the slider's and the rows' 16pt margins
		float unit = Unit();
		float left = 16 * unit;
		float width = (Bounds().Width() + 1 - 32 * unit) / kTileCount;
		float top = StatusHeight() + 16 * unit;
		return BRect(floorf(left + i * width), top,
			floorf(left + (i + 1) * width) - 1, top + _TileHeight() - 1);
	}

	enum { kSliderBrightness = 0, kSliderVolume = 1 };

	//! Brightness, then volume, under the tiles.
	BRect _Slider(int which) const
	{
		float unit = Unit();
		BRect last = _Tile(kTileCount - 1);
		float top = last.bottom + 1 + 16 * unit + which * 48 * unit;
		return BRect(_Tile(0).left, top, last.right, top + 36 * unit - 1);
	}

	bool _Pressed(BRect frame) const
	{
		return fTracking && !fSliding && frame.Contains(fDown)
			&& fabsf(fNow.y - fDown.y) <= 12 * Unit();
	}

	void _Slide(BPoint where)
	{
		BRect slider = _Slider(fSlider);
		float level = std::min(1.0f, std::max(0.0f,
			(where.x - slider.left) / slider.Width()));
		if (fSlider == kSliderBrightness) {
			level = std::max(0.1f, level);
			if (fabsf(level - fBrightness) < 0.01f)
				return;
			fBrightness = level;
			SetScreenBrightness(level);
			return;
		}
		if (fabsf(level - fVolume) < 0.01f)
			return;
		fVolume = level;
		SetVolumeLevel(level);
	}

	void _Toggle(int tile)
	{
		switch (tile) {
			case kTileWifi:
				// there is no radio off switch: the tile opens the networks
				be_app->PostMessage(kMsgShowWifi);
				Window()->PostMessage(B_QUIT_REQUESTED);
				return;
			case kTileBluetooth:
				SetBluetooth(!BluetoothOn());
				break;
			case kTileSilent:
				SetSilent(!fSilent);
				break;
			case kTilePointer:
				SetPointerShown(!PointerShown());
				break;
		}
		Refresh();
	}

	bool				fTracking;
	bigtime_t			fShownAt;
	bool				fSliding;
	BPoint				fDown;
	BPoint				fNow;
	BString				fWireless;
	int32				fWifiBars;
	float				fVolume;
	float				fBrightness;
	int					fSlider;
	bool				fSilent;
	BBitmap*			fCache;
	BString				fState;	// what the picture shows
	BView*				fCacheView;
	std::vector<Note>	fNotes;
};


//	#pragma mark - the dimmed screen


/*!	What was on the screen, darkened, under the shade: there is no window
	compositing, so it is a picture of the screen taken as the shade comes.
	A touch on it puts the shade away.
*/
class DimView : public BView {
public:
	DimView(BRect frame, BBitmap* picture, BWindow* shade)
		:
		BView(frame, "dim", B_FOLLOW_ALL, B_WILL_DRAW),
		fPicture(picture),
		fShade(shade)
	{
	}

	void AttachedToWindow()
	{
		// app_server draws a view bitmap itself, at once, where the shade
		// moves away: drawn by this window's thread, the uncovered strip
		// would show stale pixels until it got its turn
		if (fPicture != NULL)
			SetViewBitmap(fPicture);
		else
			SetViewColor(0, 0, 0);
	}

	~DimView()
	{
		delete fPicture;
	}

	void MouseDown(BPoint)
	{
		BMessenger(fShade).SendMessage(B_QUIT_REQUESTED);
	}

private:
	BBitmap*	fPicture;
	BWindow*	fShade;
};


/*!	The screen as it is now under black at \a opacity (CSS: #000 at that
	opacity over it), or NULL.
*/
static BBitmap*
DimmedScreen(float opacity)
{
	// in B_RGB32 whatever the screen's own format
	BScreen screen;
	BBitmap* picture = new BBitmap(screen.Frame(), B_RGB32);
	status_t status = picture->InitCheck();
	if (status == B_OK)
		status = screen.ReadBitmap(picture, false);
	if (status != B_OK) {
		syslog(LOG_WARNING, "RenkuMobileLauncher: no screen picture for the "
			"shade: %s", strerror(status));
		delete picture;
		return NULL;
	}

	uint32 keep = (uint32)roundf((1 - opacity) * 256);
	int32 width = picture->Bounds().IntegerWidth() + 1;
	int32 height = picture->Bounds().IntegerHeight() + 1;
	for (int32 y = 0; y < height; y++) {
		uint8* row = (uint8*)picture->Bits() + y * picture->BytesPerRow();
		for (int32 x = 0; x < width * 4; x += 4) {
			row[x] = row[x] * keep >> 8;
			row[x + 1] = row[x + 1] * keep >> 8;
			row[x + 2] = row[x + 2] * keep >> 8;
			row[x + 3] = 255;
		}
	}
	return picture;
}


//	#pragma mark - ShadeWindow


ShadeWindow::ShadeWindow(float dragY)
	:
	BWindow(BRect(0, 0, 10, 10), "Quick settings", B_NO_BORDER_WINDOW_LOOK,
		B_FLOATING_ALL_WINDOW_FEEL, B_NOT_MOVABLE | B_NOT_CLOSABLE
			| B_NOT_ZOOMABLE | B_NOT_MINIMIZABLE | B_NOT_RESIZABLE
			| B_ASYNCHRONOUS_CONTROLS, B_ALL_WORKSPACES),
	fSlideRunner(NULL),
	fSlideStart(0),
	fSlideFrom(0),
	fOpen(true),
	fClosing(false),
	fDragging(dragY >= 0),
	fGrab(-1)
{
	BRect screen = BScreen().Frame();

	// first the dimmed screen, under the shade; it takes the first click
	// as it is: else app_server activates it on a touch, which redraws the
	// whole screen twice while the shade should be sliding away
	fDim = new BWindow(screen, "Dim", B_NO_BORDER_WINDOW_LOOK,
		B_FLOATING_ALL_WINDOW_FEEL, B_NOT_MOVABLE | B_NOT_CLOSABLE
			| B_NOT_ZOOMABLE | B_NOT_MINIMIZABLE | B_NOT_RESIZABLE
			| B_AVOID_FOCUS | B_AVOID_FRONT | B_WILL_ACCEPT_FIRST_CLICK,
		B_ALL_WORKSPACES);
	fDim->AddChild(new DimView(fDim->Bounds(), DimmedScreen(0.1f), this));
	fDim->Show();

	// The shade stays in place and the window shows more or less of it,
	// from the top: moving the window would make app_server copy all of
	// it for every step (too slow to keep up with a finger), a size change
	// only draws the strip that comes or goes.
	ShadeView* view = new ShadeView(BRect(0, 0, screen.Width(), 10));
	fFull = ShadeView::PanelHeight(view->CountNotifications());
	view->ResizeTo(screen.Width(), fFull - 1);
	view->SetResizingMode(B_FOLLOW_LEFT | B_FOLLOW_TOP);
	AddChild(view);
	fView = view;
	SetSizeLimits(0, 32768, 0, 32768);
	MoveTo(0, 0);
	_SetTop(-fFull);
	// it comes down from above the screen, or follows the pulling finger
	if (fDragging)
		_Follow(dragY);
	else
		_Slide(true);
	SetPulseRate(1000000);
}


ShadeWindow::~ShadeWindow()
{
	delete fSlideRunner;
}


bool
ShadeWindow::QuitRequested()
{
	if (fClosing && _Top() <= -fFull)
		return true;
	// slide up first, then go
	fClosing = true;
	fDragging = false;
	_Slide(false);
	return false;
}


void
ShadeWindow::WindowActivated(bool active)
{
	// another app came to the front (the dimmed screen avoids the focus:
	// a touch on it puts the shade away itself)
	if (!active && !fClosing)
		PostMessage(B_QUIT_REQUESTED);
}


void
ShadeWindow::MessageReceived(BMessage* message)
{
	switch (message->what) {
		case kMsgSlide:
		{
			if (fSlideRunner == NULL)
				break;	// queued after the slide ended
			// the clock starts with the first frame: building the window
			// (the screen picture, the first draw) takes longer than a slide
			bigtime_t now = system_time();
			if (fSlideStart == 0)
				fSlideStart = now;
			// where it should be by now: a fixed time, so late frames catch
			// up instead of stuttering; opening eases out, closing eases in
			// and out so it starts moving gently instead of snapping away
			float target = fOpen ? 0 : -fFull;
			bigtime_t duration = fOpen ? kSlideTime : kCloseTime;
			float t = std::min(1.0f, (now - fSlideStart) / (float)duration);
			float eased = fOpen ? 1 - (1 - t) * (1 - t) * (1 - t)
				: t < 0.5f ? 4 * t * t * t
					: 1 - (2 - 2 * t) * (2 - 2 * t) * (2 - 2 * t) / 2;
			float top = floorf(fSlideFrom + (target - fSlideFrom) * eased
				+ 0.5f);
			_SetTop(top);
			if (t >= 1) {
				delete fSlideRunner;
				fSlideRunner = NULL;
				if (!fOpen) {
					if (fDim->Lock())
						fDim->Quit();
					Quit();
				}
			}
			break;
		}
		case kMsgShadeDrag:
			// only the newest move: the finger is faster than the window
			if (fDragging && MessageQueue()->FindMessage(kMsgShadeDrag) == NULL)
				_Follow(message->GetFloat("y", 0));
			break;
		case kMsgShadeRelease:
		{
			if (!fDragging)
				break;
			fDragging = false;
			_Follow(message->GetFloat("y", 0));
			// as iOS: a flick decides, else where it was let go
			float velocity = message->GetFloat("velocity", 0);
			float flick = 300 * renku::Unit();	// points per second
			bool open = velocity > flick
				|| (velocity > -flick && _Top() + fFull > fFull / 3);
			if (open)
				_Slide(true);
			else
				PostMessage(B_QUIT_REQUESTED);
			break;
		}
		case B_PULSE:
			((ShadeView*)fView)->Refresh();
			break;
		default:
			BWindow::MessageReceived(message);
	}
}


//!	Where the shade's top would be, were it moving: -fFull is all hidden.
float
ShadeWindow::_Top()
{
	return Frame().Height() + 1 - fFull;
}


//!	Shows the shade's lower part from top on, as if it had moved there.
void
ShadeWindow::_SetTop(float top)
{
	// a window is at least one line: hidden is that line, the status bar
	float visible = std::max(1.0f, std::min(fFull, fFull + floorf(top)));
	if (visible != Frame().Height() + 1
		|| Frame().Width() != fView->Bounds().Width()) {
		ResizeTo(fView->Bounds().Width(), visible - 1);
	}
}


//!	The shade's bottom edge under the finger; pulled past its full length
//!	it waits there, and the way back up starts with the finger's first move.
void
ShadeWindow::_Follow(float y)
{
	if (fGrab < 0 || y - fGrab > 0)
		fGrab = std::max(y, fFull);
	_SetTop(std::min(0.0f, std::max(-fFull, y - fGrab)));
}


void
ShadeWindow::_Slide(bool open)
{
	fOpen = open;
	fSlideStart = 0;
	fSlideFrom = _Top();
	if (fSlideRunner != NULL)
		return;
	BMessage slide(kMsgSlide);
	fSlideRunner = new BMessageRunner(BMessenger(this), &slide, kSlideFrame);
}
