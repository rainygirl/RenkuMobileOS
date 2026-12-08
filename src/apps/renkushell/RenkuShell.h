/*
 * RenkuMobileOS shell: top bar, widget launcher, full screen menu, Wi-Fi,
 * Bluetooth.
 * Distributed under the terms of the MIT License.
 */
#ifndef RENKU_SHELL_H
#define RENKU_SHELL_H


#include <Application.h>
#include <Bitmap.h>
#include <Entry.h>
#include <Messenger.h>
#include <Screen.h>
#include <String.h>
#include <View.h>
#include <Window.h>

#include <vector>


#define RENKU_SHELL_SIGNATURE "application/x-vnd.RenkuMobile-Shell"

enum {
	kMsgShowMenu		= 'rmSM',
	kMsgHideMenu		= 'rmHM',
	kMsgShowWifi		= 'rmSW',
	kMsgHideWifi		= 'rmHW',
	kMsgLaunch			= 'rmLA',
	kMsgReboot			= 'rmRB',
	kMsgShutDown		= 'rmSD',
	kMsgScanDone		= 'rmSc',
	kMsgJoinDone		= 'rmJn',
	kMsgKey				= 'rmKy',
	kMsgReloadApps		= 'rmRA',
	kMsgToggleBluetooth	= 'rmBT',
	kMsgShowBluetooth	= 'rmSB',
	kMsgHideBluetooth	= 'rmHB',
	kMsgBluetoothDone	= 'rmBd',
	kMsgPowerButton		= 'rmPB',	// from volumekeys: the side button
	kMsgHideHome		= 'rmHH',
	kMsgTogglePointer	= 'rmTP',
	kMsgShowShade		= 'rmQS',	// from renku_gestures: a pull down
	kMsgShadeDrag		= 'rmQD',	// the pulling finger moved ("y")
	kMsgShadeRelease	= 'rmQU',	// it lifted ("y", "velocity")
	kMsgShowLocale		= 'rmSL',
	kMsgFrontChanged	= 'rmFC',
	kMsgHideLocale		= 'rmHL',
	kMsgShowDisplay		= 'rmDP',
	kMsgHideDisplay		= 'rmHP',
};


/*!	The screen brightness, 0.1 to 1 (app_server darkens the picture: see
	patches/0019-software-brightness.patch), or -1 when it cannot be set.
*/
static inline float
ScreenBrightness()
{
	float brightness;
	if (BScreen().GetBrightness(&brightness) != B_OK)
		return -1;
	return brightness;
}


static inline void
SetScreenBrightness(float brightness)
{
	BScreen().SetBrightness(brightness < 0.1f ? 0.1f
		: brightness > 1.0f ? 1.0f : brightness);
}


struct AppEntry {
	BString		name;
	entry_ref	ref;
	BBitmap*	icon;
	int32		group;		// 0 = apps, 1 = preferences
};


// Scale unit: one iPhone "point". iPhone X is 375 points wide (1125 px).
float ShellUnit();
void LoadApps(std::vector<AppEntry>& apps, float iconSize);
void FreeApps(std::vector<AppEntry>& apps);
BString CurrentAddress();
BString CurrentWirelessName(BString* deviceName = NULL,
	int32* bars = NULL);
int32 WifiBars(uint8 signal);
BString CurrentUserName();
void DrawAlphaBitmap(BView* view, BBitmap* bitmap, BRect where);
bool BluetoothOn();
void SetBluetooth(bool on);
bool PointerShown();
void SetPointerShown(bool shown);
BString CurrentAddress();
BString CurrentWirelessName(BString* deviceName, int32* bars);


// One entry of a page's list: a caption line, a section label, a row.
struct ListItem {
	int32		kind;		// kItemCaption, kItemSection, kItemRow
	int32		id;
	float		top;		// below the header, before scrolling
	float		height;
	bool		first;		// first row of its group
	bool		last;		// last row of its group
};

enum {
	kItemCaption = 0,
	kItemSection,
	kItemRow
};


class BMessageRunner;


// Touch-scrollable list base: drag scrolls, a short press is a tap.
class TouchView : public BView {
public:
							TouchView(BRect frame, const char* name,
								uint32 resizingMode);
	virtual					~TouchView();

	virtual	void			MessageReceived(BMessage* message);

	virtual	void			MouseDown(BPoint where);
	virtual	void			MouseMoved(BPoint where, uint32 transit,
								const BMessage* dragMessage);
	virtual	void			MouseUp(BPoint where);

			// whether \a frame is being touched: drawn pressed
			bool			IsPressed(BRect frame) const
								{ return fPressShown && frame.Contains(
									fDownPoint); }

protected:
	virtual	void			Tapped(BPoint where) = 0;
	// a finger held still: true when it was used (then it is no tap)
	virtual	bool			LongPressed(BPoint where) { return false; }
	virtual	float			ContentHeight() = 0;
	virtual	float			ScrollTop() { return 0; }

			float			fScroll;

private:
			BPoint			fDownPoint;
			float			fDownScroll;
			bool			fTracking;
			bool			fDragging;
			bool			fPressShown;

			// a fling: the list goes on after the finger lifts
			struct Sample {
				float		y;
				bigtime_t	when;
			};
	static	const int32		kSamples = 8;
			void			_Sample(float y);
			float			_MaxScroll();
			bool			_StopFling();

			float			fVelocity;		// points per second, down
			Sample			fSamples[kSamples];
			int32			fSampleCount;
			BMessageRunner*	fFlingRunner;
			bigtime_t		fFlingTime;
			BMessageRunner*	fLongPressRunner;
};


/*!	The launcher: the clock and the apps grid: the
	three apps (Radio, Terminal, Settings), then any other running app; a
	running app is marked on its icon. On the desktop it is the
	home screen; \a overlay makes it the home that the power button brings
	up over running apps, which hides again once an app is chosen.
*/
class LauncherView : public TouchView {
public:
							LauncherView(BRect frame, bool overlay);
	virtual					~LauncherView();

	virtual	void			AttachedToWindow();
	virtual	void			Draw(BRect updateRect);
	virtual	void			Pulse();
	virtual	void			FrameResized(float width, float height);

			void			ReloadApps();
			void			UpdateRunning();

protected:
	virtual	void			Tapped(BPoint where);
	virtual	float			ContentHeight();

private:
	struct Entry {
		BString		name;
		const char*	path;		// NULL: the shell's own Settings
		BBitmap*	icon;
		int32		fallback;	// renku::Icon without an icon file
		rgb_color	color;
		team_id		team;		// running as this team, or -1
		bool		wasRunning;	// at the last look
	};
	// a running app that is not one of the entries
	struct Running {
		team_id		team;
		BString		name;
		BBitmap*	icon;
	};

			void			_Layout();
			BRect			_EntryRect(int32 index);
			void			_Open(team_id team, const char* path);
			void			_FreeRunning();

			// the sheet a long press on a running app brings up
			BRect			_SheetRect();
			BRect			_QuitRect();
			BRect			_CancelRect();
	virtual	bool			LongPressed(BPoint where);

			team_id			fSheetTeam;		// the app the sheet is for, or -1
			BString			fSheetName;
			bool			fOverlay;
			std::vector<Entry> fEntries;
			std::vector<Running> fRunning;
			BRect			fClock;
			float			fAppsTop;
			float			fCellWidth;
};


class TopBarView : public BView {
public:
							TopBarView(BRect frame);

	virtual	void			Draw(BRect updateRect);
	virtual	void			MouseUp(BPoint where);
	virtual	void			MouseDown(BPoint where);
	virtual	void			Pulse();

private:
			BRect			_ButtonRect();
			BString			fWireless;
			int32			fWifiBars;
};


class ShellWindow : public BWindow {
public:
							ShellWindow(bool overlay = false);

	virtual	void			MessageReceived(BMessage* message);
	virtual	bool			QuitRequested();
	virtual	void			ScreenChanged(BRect frame, color_space mode);

			// the home over the apps (the power button's), not the desktop
			bool			IsOverlay() const { return fOverlay; }

private:
			void			_Place(BRect frame);

			bool			fOverlay;
			TopBarView*		fTopBar;
			LauncherView*	fLauncher;
};


class MenuView : public TouchView {
public:
							MenuView(BRect frame);
	virtual					~MenuView();

	virtual	void			Draw(BRect updateRect);
	virtual	void			AttachedToWindow();

protected:
	virtual	void			Tapped(BPoint where);
	virtual	float			ContentHeight();
	virtual	float			ScrollTop();

private:
	struct Row {
		BString		label;
		uint32		what;
		int32		app;		// index into fApps, or -1
		bool		header;
		int32		icon;		// renku::Icon for rows without an app
		rgb_color	color;
	};
			void			_Build();
			std::vector<ListItem> _Items();

			std::vector<AppEntry> fApps;
			std::vector<Row> fRows;
			float			fRowHeight;
			float			fHeaderHeight;
};


class MenuWindow : public BWindow {
public:
							MenuWindow(BWindow* shell);

	virtual	void			MessageReceived(BMessage* message);

private:
			BWindow*		fShell;
};


class KeyboardView : public BView {
public:
							KeyboardView(BRect frame, BHandler* target);

	virtual	void			Draw(BRect updateRect);
	virtual	void			MouseDown(BPoint where);

	static	float			PreferredHeight(float width);

private:
			const char*		_Row(int32 row);
			BRect			_KeyRect(int32 row, int32 index, int32 count,
								float* width = NULL);

			BHandler*		fTarget;
			int32			fLayer;		// 0 lower, 1 upper, 2 symbols
};


class WifiView : public TouchView {
public:
							WifiView(BRect frame);

	virtual	void			AttachedToWindow();
	virtual	void			Draw(BRect updateRect);
	virtual	void			MessageReceived(BMessage* message);
	virtual	void			KeyDown(const char* bytes, int32 numBytes);

protected:
	virtual	void			Tapped(BPoint where);
	virtual	float			ContentHeight();
	virtual	float			ScrollTop();

private:
	struct Network {
		BString		name;
		uint8		signal;
		bool		secured;
	};
			void			_Scan();
			void			_Join();
			void			_SetPasswordMode(bool on);
			void			_SetConnected(const BString& name);
			std::vector<ListItem> _Items();
			BRect			_SheetFrame();
	static	status_t		_ScanThread(void* data);
	static	status_t		_JoinThread(void* data);

			BString			fDevice;
			BString			fStatus;
			BString			fConnected;
			std::vector<Network> fNetworks;
			int32			fSelected;
			bool			fPasswordMode;
			BString			fPassword;
			bool			fBusy;
			float			fRowHeight;
			float			fHeaderHeight;
			KeyboardView*	fKeyboard;
};


class WifiWindow : public BWindow {
public:
							WifiWindow();

	virtual	void			MessageReceived(BMessage* message);
};


class BluetoothView : public TouchView {
public:
							BluetoothView(BRect frame);

	virtual	void			AttachedToWindow();
	virtual	void			Draw(BRect updateRect);
	virtual	void			MessageReceived(BMessage* message);
	virtual	void			Pulse();

protected:
	virtual	void			Tapped(BPoint where);
	virtual	float			ContentHeight();
	virtual	float			ScrollTop();

private:
	struct Device {
		BString		address;
		BString		name;
		bool		audio;
	};
			void			_Run(const char* command);
	static	status_t		_RunThread(void* data);
			void			_Parse(const char* command, const char* output);
			std::vector<Device> _Rows();
			std::vector<ListItem> _Items();
			BString			_NameOf(const BString& address);
			void			_LoadNames();
			void			_SaveNames();

			std::vector<Device> fDevices;
			std::vector<Device> fKnown;		// names seen before
			BString			fCurrent;		// the sound goes to this address
			BString			fState;
			BString			fStatus;
			bool			fBusy;
			float			fRowHeight;
			float			fHeaderHeight;
};


class BluetoothWindow : public BWindow {
public:
							BluetoothWindow();

	virtual	void			MessageReceived(BMessage* message);
};


/*!	Locale, as a page: the language, the region (formats) and the clock,
	each language or region picked from a list of its own.
*/
class LocaleView : public TouchView {
public:
							LocaleView(BRect frame);

	virtual	void			Draw(BRect updateRect);

protected:
	virtual	void			Tapped(BPoint where);
	virtual	float			ContentHeight();
	virtual	float			ScrollTop();

private:
	struct Choice {
		BString		code;
		BString		name;
		BString		detail;
	};
	enum { kPageMain = 0, kPageLanguage, kPageRegion };

			std::vector<ListItem> _Items();
			void			_LoadChoices();
			void			_Show(int32 page);
			BString			_CurrentLanguage();
			BString			_CurrentRegion();
			bool			_Use24Hour();
			BString			_Example();

			int32			fPage;
			std::vector<Choice> fLanguages;
			std::vector<Choice> fRegions;
			float			fHeaderHeight;
};


class LocaleWindow : public BWindow {
public:
							LocaleWindow();

	virtual	void			MessageReceived(BMessage* message);
};


/*!	Display, as a page: the brightness slider. */
class DisplayView : public BView {
public:
							DisplayView(BRect frame);

	virtual	void			Draw(BRect updateRect);
	virtual	void			MouseDown(BPoint where);
	virtual	void			MouseMoved(BPoint where, uint32 transit,
								const BMessage* dragMessage);
	virtual	void			MouseUp(BPoint where);

private:
			BRect			_Slider() const;
			void			_Slide(BPoint where);

			float			fBrightness;
			bool			fSliding;
};


class DisplayWindow : public BWindow {
public:
							DisplayWindow();

	virtual	void			MessageReceived(BMessage* message);
};


class BMessageRunner;


/*!	The quick settings shade (Shade.cpp): toggles, the volume and the
	notifications, slid down from the status bar.
*/
class ShadeWindow : public BWindow {
public:
							ShadeWindow(float dragY = -1);
	virtual					~ShadeWindow();

	virtual	bool			QuitRequested();
	virtual	void			WindowActivated(bool active);
	virtual	void			MessageReceived(BMessage* message);

private:
			void			_Slide(bool open);
			void			_Follow(float y);
			float			_Top();
			void			_SetTop(float top);

			BView*			fView;
			BWindow*		fDim;		// the dimmed screen under it
			BMessageRunner*	fSlideRunner;
			bigtime_t		fSlideStart;
			float			fSlideFrom;
			bool			fOpen;
			bool			fClosing;
			bool			fDragging;	// following a finger
			float			fGrab;		// finger y at the bottom edge
			float			fFull;		// the shade's height
};


class RenkuShellApp : public BApplication {
public:
							RenkuShellApp();

	virtual	void			ReadyToRun();
	virtual	void			MessageReceived(BMessage* message);

private:
			void			_PowerButton();

			ShellWindow*	fShell;
			ShellWindow*	fHome;		// the launcher over running apps
			BWindow*		fScreenOff;	// black over everything, or NULL
			BMessenger		fMenu;
			BMessenger		fWifi;
			BMessenger		fBluetooth;
			BMessenger		fShade;
			BMessenger		fLocale;
			BMessenger		fDisplay;
};


#endif	// RENKU_SHELL_H
