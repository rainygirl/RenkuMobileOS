/*
 * RenkuMobileOS shell: top bar, widget launcher, full screen menu, Wi-Fi.
 * Distributed under the terms of the MIT License.
 */


#include "RenkuShell.h"
#include "RenkuMobileUI.h"

#include <AppFileInfo.h>
#include <Directory.h>
#include <File.h>
#include <FindDirectory.h>
#include <Font.h>
#include <Gradient.h>
#include <GradientLinear.h>
#include <NetworkAddress.h>
#include <NetworkDevice.h>
#include <NetworkInterface.h>
#include <NetworkRoster.h>
#include <Node.h>
#include <NodeInfo.h>
#include <Path.h>
#include <LaunchRoster.h>
#include <Roster.h>
#include <Screen.h>

#include <AppServerLink.h>
#include <Autolock.h>
#include <fs_attr.h>
#include <TranslationUtils.h>
#include <MessageRunner.h>
#include <Country.h>
#include <DateFormat.h>
#include <FormattingConventions.h>
#include <Language.h>
#include <Locale.h>
#include <LocaleRoster.h>
#include <MutableLocaleRoster.h>
#include <TimeFormat.h>
#include <RosterPrivate.h>
#include <ServerProtocol.h>
#include <WindowInfo.h>
#include <WindowPrivate.h>

#include <algorithm>
#include <ctype.h>
#include <math.h>
#include <net/if.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>


// The look of the menu, settings pages and keyboard is the Renku Mobile
// design system (RenkuMobileUI.h): BeOS colours and bevels, the yellow tab
// header, flat grouped lists. The launcher keeps its own look.
static const rgb_color kBeYellow = {255, 203, 0, 255};
static const rgb_color kBeShadow = {152, 152, 152, 255};

// top bar and launcher
static const rgb_color kBarColor = {0, 0, 0, 255};
static const rgb_color kTextColor = {255, 255, 255, 255};
// keyboard, night theme: dark keys on a darker tray
static const rgb_color kKeyLabel = {242, 242, 242, 255};
static const rgb_color kKeyboardBackground = {20, 20, 20, 255};
static const rgb_color kKeyColor = {68, 68, 68, 255};
static const rgb_color kKeySpecialColor = {44, 44, 44, 255};


//	#pragma mark - helpers


float
ShellUnit()
{
	BScreen screen;
	BRect frame = screen.Frame();
	float width = frame.Width() + 1;
	float height = frame.Height() + 1;
	float unit = std::min(width / 375.0f, height / 667.0f);
	return std::max(1.0f, floorf(unit * 4 + 0.5f) / 4);
}


/*!	Height of the notch on iPhone X class screens (tall, 19.5:9), in pixels:
	text there is hidden behind the sensor housing, so the left ear only
	carries what fits next to it and the title goes below.
*/
static const char* kShellTab = "RenkuMobileOS";


/*!	The status bar, and the row under it when the shell's tab does not fit
	beside the notch.
*/
static float
TopBarHeight()
{
	float height = renku::StatusBarHeight();
	if (!renku::YellowTabInEar(kShellTab, false))
		height += floorf(8 * ShellUnit()) + renku::TabHeight();
	return height;
}


static void
UseFont(BView* view, float size, bool bold = false)
{
	BFont font(bold ? be_bold_font : be_plain_font);
	font.SetSize(size);
	view->SetFont(&font);
}


static float
FontAscent(BView* view)
{
	font_height height;
	view->GetFontHeight(&height);
	return height.ascent;
}


static float
FontLineHeight(BView* view)
{
	font_height height;
	view->GetFontHeight(&height);
	return height.ascent + height.descent;
}


void
DrawAlphaBitmap(BView* view, BBitmap* bitmap, BRect where)
{
	if (bitmap == NULL)
		return;
	view->SetDrawingMode(B_OP_ALPHA);
	view->SetBlendingMode(B_PIXEL_ALPHA, B_ALPHA_OVERLAY);
	view->DrawBitmap(bitmap, bitmap->Bounds(), where,
		B_FILTER_BITMAP_BILINEAR);
	view->SetDrawingMode(B_OP_COPY);
}


static void
DrawCentered(BView* view, const char* text, BRect rect)
{
	BString truncated(text);
	BFont font;
	view->GetFont(&font);
	font.TruncateString(&truncated, B_TRUNCATE_END, rect.Width());
	float width = view->StringWidth(truncated.String());
	float ascent = FontAscent(view);
	float lineHeight = FontLineHeight(view);
	view->DrawString(truncated.String(),
		BPoint(rect.left + (rect.Width() - width) / 2,
			rect.top + (rect.Height() - lineHeight) / 2 + ascent));
}


/*!	Signal strength (as the driver reports it, 0 to 100) as 1 to 3 bars. */
int32
WifiBars(uint8 signal)
{
	if (signal >= 40)
		return 3;
	if (signal >= 25)
		return 2;
	return 1;
}


static const float kPageMargin = 16;
	// in units


/*!	The Wi-Fi bars, network name and Bluetooth state for the status bar,
	looked up at most every two seconds: pages redraw on every scroll step.
*/
static void
StatusIcons(int32* bars, bool* bluetooth, BString* wireless = NULL)
{
	static bigtime_t sChecked = 0;
	static int32 sBars = 0;
	static bool sBluetooth = false;
	static BString sWireless;
	if (system_time() - sChecked > 2000000) {
		sWireless = CurrentWirelessName(NULL, &sBars);
		sBluetooth = BluetoothOn();
		sChecked = system_time();
	}
	if (bars != NULL)
		*bars = sBars;
	if (bluetooth != NULL)
		*bluetooth = sBluetooth;
	if (wireless != NULL)
		*wireless = sWireless;
}


/*!	A page's header: the status bar, the yellow tab "< \a tab" (tapping it
	goes back) and the large \a title.
*/
static void
DrawPageHeader(BView* view, const char* tab, const char* title)
{
	renku::Header header;
	header.tab = tab;
	header.back = true;
	header.title = title;
	int32 bars;
	StatusIcons(&bars, &header.bluetooth);
	header.wifiBars = bars;
	renku::DrawHeader(view, header);
}


static float
PageHeaderHeight()
{
	return renku::HeaderHeight(true);
}


/*!	Whether \a where is on the yellow tab's row, left half: the back button. */
static bool
OnBackLine(BPoint where)
{
	// the tab's row, or beside the notch where a short tab goes
	float unit = ShellUnit();
	float top = renku::StatusBarHeight();
	return where.y < top + 50 * unit && where.x < 240 * unit;
}


//	#pragma mark - list layout


static void
AddItem(std::vector<ListItem>& items, int32 kind, int32 id, float height)
{
	ListItem item;
	item.kind = kind;
	item.id = id;
	item.top = items.empty() ? 0 : items.back().top + items.back().height;
	item.height = height;
	item.first = kind == kItemRow
		&& (items.empty() || items.back().kind != kItemRow);
	item.last = kind == kItemRow;
	if (!items.empty() && items.back().kind == kItemRow && kind == kItemRow)
		items.back().last = false;
	items.push_back(item);
}


static float
ItemsHeight(const std::vector<ListItem>& items)
{
	if (items.empty())
		return 0;
	return items.back().top + items.back().height + 24 * ShellUnit();
}


/*!	The frame of \a item in the view, below \a headerHeight, scrolled. */
static BRect
ItemFrame(BView* view, const ListItem& item, float headerHeight, float scroll)
{
	float top = floorf(headerHeight + item.top - scroll);
	return BRect(0, top, view->Bounds().right, top + item.height - 1);
}


/*!	The row \a where hits, as an index into \a items, or -1. */
static int32
HitItem(const std::vector<ListItem>& items, BPoint where, float headerHeight,
	float scroll)
{
	float y = where.y - headerHeight + scroll;
	for (size_t i = 0; i < items.size(); i++) {
		if (items[i].kind == kItemRow && y >= items[i].top
			&& y < items[i].top + items[i].height)
			return i;
	}
	return -1;
}


/*!	Draws a row of a list and, under the last row of a group, the group's
	closing hairline.
*/
static void
DrawListRow(BView* view, BRect frame, const ListItem& item, renku::Row& row)
{
	row.first = item.first;
	TouchView* touch = dynamic_cast<TouchView*>(view);
	if (touch != NULL && touch->IsPressed(frame))
		row.pressed = true;
	renku::DrawRow(view, frame, row);
	if (item.last) {
		float hair = std::max(1.0f, floorf(ShellUnit() / 2));
		renku::FillLine(view, frame.bottom - hair + 1, frame.left,
			frame.right);
	}
}


static void
DrawCaption(BView* view, BRect frame, const char* text)
{
	view->SetHighColor(renku::kMuted);
	renku::SetFont(view, 14);
	renku::DrawText(view, text, frame.InsetByCopy(kPageMargin * ShellUnit(),
		0));
}


static void
LoadAppsFrom(const char* path, int32 group, float iconSize,
	std::vector<AppEntry>& apps)
{
	BDirectory directory(path);
	if (directory.InitCheck() != B_OK)
		return;

	entry_ref ref;
	while (directory.GetNextRef(&ref) == B_OK) {
		BEntry entry(&ref, true);
		struct stat st;
		if (entry.GetStat(&st) != B_OK || !S_ISREG(st.st_mode)
			|| (st.st_mode & S_IXUSR) == 0)
			continue;

		entry_ref target;
		if (entry.GetRef(&target) != B_OK)
			continue;

		// the launcher itself is the home, not one of the apps
		if (strcmp(ref.name, "RenkuMobileLauncher") == 0
			|| strcmp(ref.name, "RenkuShell") == 0)
			continue;

		bool duplicate = false;
		for (size_t i = 0; i < apps.size(); i++) {
			if (apps[i].ref == target || apps[i].name == ref.name)
				duplicate = true;
		}
		if (duplicate)
			continue;

		AppEntry app;
		app.name = ref.name;
		app.ref = target;
		app.group = group;
		app.icon = new BBitmap(BRect(0, 0, iconSize - 1, iconSize - 1),
			B_RGBA32);
		status_t status = BNodeInfo::GetTrackerIcon(&target, app.icon,
			(icon_size)(int32)iconSize);
		if (status != B_OK) {
			// packaged apps keep their icon in resources, not attributes
			BFile file(&target, B_READ_ONLY);
			BAppFileInfo info(&file);
			status = info.GetIcon(app.icon, (icon_size)(int32)iconSize);
		}
		if (status != B_OK) {
			delete app.icon;
			app.icon = NULL;
		}
		apps.push_back(app);
	}
}


void
LoadApps(std::vector<AppEntry>& apps, float iconSize)
{
	FreeApps(apps);

	LoadAppsFrom("/boot/system/apps", 0, iconSize, apps);
	LoadAppsFrom("/boot/system/non-packaged/apps", 0, iconSize, apps);
	LoadAppsFrom("/boot/home/config/non-packaged/apps", 0, iconSize, apps);
	LoadAppsFrom("/boot/home/config/apps", 0, iconSize, apps);
	LoadAppsFrom("/boot/system/preferences", 1, iconSize, apps);

	std::sort(apps.begin(), apps.end(),
		[](const AppEntry& a, const AppEntry& b) {
			if (a.group != b.group)
				return a.group < b.group;
			return strcasecmp(a.name.String(), b.name.String()) < 0;
		});
}


void
FreeApps(std::vector<AppEntry>& apps)
{
	for (size_t i = 0; i < apps.size(); i++)
		delete apps[i].icon;
	apps.clear();
}


BString
CurrentAddress()
{
	BNetworkRoster& roster = BNetworkRoster::Default();
	BNetworkInterface interface;
	uint32 cookie = 0;
	while (roster.GetNextInterface(&cookie, interface) == B_OK) {
		uint32 flags = interface.Flags();
		if ((flags & IFF_LOOPBACK) != 0 || (flags & IFF_UP) == 0)
			continue;

		int32 count = interface.CountAddresses();
		for (int32 i = 0; i < count; i++) {
			BNetworkInterfaceAddress address;
			if (interface.GetAddressAt(i, address) != B_OK)
				continue;
			if (address.Address().Family() != AF_INET
				|| address.Address().IsEmpty())
				continue;
			return address.Address().ToString(false);
		}
	}
	return BString();
}


BString
CurrentWirelessName(BString* deviceName, int32* bars)
{
	if (bars != NULL)
		*bars = 0;
	BNetworkRoster& roster = BNetworkRoster::Default();
	BNetworkInterface interface;
	uint32 cookie = 0;
	while (roster.GetNextInterface(&cookie, interface) == B_OK) {
		BNetworkDevice device(interface.Name());
		if (!device.IsWireless())
			continue;
		if (deviceName != NULL)
			*deviceName = interface.Name();

		uint32 networkCookie = 0;
		wireless_network network;
		if (device.GetNextAssociatedNetwork(networkCookie, network) == B_OK) {
			if (bars != NULL)
				*bars = WifiBars(network.signal_strength);
			return BString(network.name);
		}
		if (device.HasLink()) {
			// associated, but the network is no longer in the scan results
			if (bars != NULL)
				*bars = 2;
			return BString("Wi-Fi");
		}
		return BString();
	}
	return BString();
}


BString
CurrentUserName()
{
	struct passwd* entry = getpwuid(geteuid());
	if (entry != NULL && entry->pw_name != NULL)
		return BString(entry->pw_name);
	return BString("user");
}


//	#pragma mark - TouchView


TouchView::TouchView(BRect frame, const char* name, uint32 resizingMode)
	:
	BView(frame, name, resizingMode,
		B_WILL_DRAW | B_FRAME_EVENTS | B_PULSE_NEEDED),
	fScroll(0),
	fTracking(false),
	fDragging(false),
	fPressShown(false),
	fVelocity(0),
	fSampleCount(0),
	fFlingRunner(NULL),
	fFlingTime(0),
	fLongPressRunner(NULL)
{
}


TouchView::~TouchView()
{
	delete fFlingRunner;
	delete fLongPressRunner;
}


static const uint32 kMsgLongPress = 'tvLP';
static const bigtime_t kLongPressTime = 600000;


static const uint32 kMsgFling = 'tvFl';
static const bigtime_t kFlingFrame = 16000;
static const float kFlingDecay = 0.325f;	// s: the speed falls by e in it


void
TouchView::MouseDown(BPoint where)
{
	SetMouseEventMask(B_POINTER_EVENTS, B_NO_POINTER_HISTORY);
	// a finger on a moving list stops it, and is not a tap
	bool wasFlinging = _StopFling();
	fDownPoint = where;
	fDownScroll = fScroll;
	fTracking = true;
	fDragging = wasFlinging;
	fSampleCount = 0;
	_Sample(where.y);
	// what the finger is on shows pressed until it lifts or scrolls
	fPressShown = !wasFlinging;
	Invalidate();

	delete fLongPressRunner;
	BMessage longPress(kMsgLongPress);
	fLongPressRunner = new BMessageRunner(BMessenger(this), &longPress,
		kLongPressTime, 1);
}


/*!	Keeps the last finger positions, to know how fast it went on lifting. */
void
TouchView::_Sample(float y)
{
	if (fSampleCount == kSamples) {
		memmove(fSamples, fSamples + 1, sizeof(fSamples[0]) * (kSamples - 1));
		fSampleCount--;
	}
	fSamples[fSampleCount].y = y;
	fSamples[fSampleCount].when = system_time();
	fSampleCount++;
}


float
TouchView::_MaxScroll()
{
	float visible = Bounds().Height() - ScrollTop();
	return std::max(0.0f, ContentHeight() - visible);
}


bool
TouchView::_StopFling()
{
	if (fFlingRunner == NULL)
		return false;
	delete fFlingRunner;
	fFlingRunner = NULL;
	fVelocity = 0;
	return true;
}


void
TouchView::MessageReceived(BMessage* message)
{
	if (message->what == kMsgLongPress) {
		delete fLongPressRunner;
		fLongPressRunner = NULL;
		if (fTracking && !fDragging && LongPressed(fDownPoint)) {
			// used: the lift is no tap
			fTracking = false;
			fPressShown = false;
			Invalidate();
		}
		return;
	}
	if (message->what != kMsgFling) {
		BView::MessageReceived(message);
		return;
	}
	if (fFlingRunner == NULL)
		return;
	// the list keeps going and slows down (exponentially, as iOS does)
	bigtime_t now = system_time();
	float dt = (now - fFlingTime) / 1000000.0f;
	fFlingTime = now;
	float scroll = fScroll + fVelocity * dt;
	fVelocity *= expf(-dt / kFlingDecay);
	float maxScroll = _MaxScroll();
	if (scroll <= 0 || scroll >= maxScroll)
		fVelocity = 0;
	scroll = std::min(maxScroll, std::max(0.0f, scroll));
	if (scroll != fScroll) {
		fScroll = scroll;
		Invalidate();
	}
	if (fabsf(fVelocity) < 20 * ShellUnit())
		_StopFling();
}


void
TouchView::MouseMoved(BPoint where, uint32 transit,
	const BMessage* dragMessage)
{
	if (!fTracking)
		return;

	float delta = where.y - fDownPoint.y;
	if (!fDragging && fabsf(delta) > 8 * ShellUnit()) {
		fDragging = true;
		fPressShown = false;
		Invalidate();
	}
	_Sample(where.y);
	if (!fDragging)
		return;

	float scroll = std::min(_MaxScroll(), std::max(0.0f,
		fDownScroll - delta));
	if (scroll != fScroll) {
		fScroll = scroll;
		Invalidate();
	}
}


void
TouchView::MouseUp(BPoint where)
{
	delete fLongPressRunner;
	fLongPressRunner = NULL;
	bool tap = fTracking && !fDragging;
	if (fTracking && fDragging) {
		// how fast the finger went over its last 100 ms: the list goes on
		_Sample(where.y);
		bigtime_t now = system_time();
		int32 first = fSampleCount - 1;
		while (first > 0 && now - fSamples[first - 1].when < 100000)
			first--;
		const Sample& from = fSamples[first];
		const Sample& to = fSamples[fSampleCount - 1];
		float dt = (to.when - from.when) / 1000000.0f;
		if (dt > 0.01f && now - to.when < 60000) {
			fVelocity = -(to.y - from.y) / dt;
			if (fabsf(fVelocity) > 300 * ShellUnit()) {
				fFlingTime = now;
				BMessage fling(kMsgFling);
				fFlingRunner = new BMessageRunner(BMessenger(this), &fling,
					kFlingFrame);
			}
		}
	}
	fTracking = false;
	fDragging = false;
	if (fPressShown) {
		fPressShown = false;
		Invalidate();
	}
	if (tap)
		Tapped(where);
}


//	#pragma mark - wallpaper


// Tracker's background attribute on the Desktop folder (Background.h)
static const char* kBackgroundInfo = "be:bgndimginfo";
static const char* kBackgroundImage = "be:bgndimginfopath";

// NASA/ESA/CSA Webb, CC BY 4.0: the credit is in CREDITS next to it
static const char* kDefaultWallpaper = "/boot/system/non-packaged/data/"
	"backgrounds/webb-pillars-of-creation.jpg";

// Wallpaper.cpp
BBitmap* LoadPicture(const char* path);

static BLocker sWallpaperLock("wallpaper");
static BString sWallpaperPath;
static BBitmap* sWallpaper = NULL;


/*!	The picture Backgrounds set for the desktop, or the default one. */
static BString
WallpaperPath()
{
	BPath desktop;
	if (find_directory(B_DESKTOP_DIRECTORY, &desktop) == B_OK) {
		BNode node(desktop.Path());
		attr_info info;
		if (node.GetAttrInfo(kBackgroundInfo, &info) == B_OK
			&& info.size > 0 && info.size < 65536) {
			char* buffer = new char[info.size];
			BMessage settings;
			const char* path;
			if (node.ReadAttr(kBackgroundInfo, B_MESSAGE_TYPE, 0, buffer,
					info.size) == info.size
				&& settings.Unflatten(buffer) == B_OK
				&& settings.FindString(kBackgroundImage, &path) == B_OK
				&& path[0] != '\0') {
				BString result(path);
				delete[] buffer;
				return result;
			}
			delete[] buffer;
		}
	}
	return kDefaultWallpaper;
}


/*!	The wallpaper at the size of the screen (cropped to fill it, darkened a
	little so white text stays readable), or NULL. Loaded again when
	Backgrounds picks another picture. Call with sWallpaperLock held.
*/
static BBitmap*
Wallpaper()
{
	BString path = WallpaperPath();
	if (path == sWallpaperPath)
		return sWallpaper;
	sWallpaperPath = path;
	delete sWallpaper;
	sWallpaper = NULL;

	BBitmap* picture = LoadPicture(path.String());
	if (picture == NULL)
		return NULL;
	BRect screen = BScreen().Frame().OffsetToCopy(0, 0);
	BBitmap* scaled = new BBitmap(screen, B_RGB32, true);
	BView* view = new BView(screen, "wallpaper", B_FOLLOW_NONE, 0);
	scaled->AddChild(view);
	scaled->Lock();
	// cover the screen, the middle of the picture
	BRect source = picture->Bounds();
	float scale = std::max((screen.Width() + 1) / (source.Width() + 1),
		(screen.Height() + 1) / (source.Height() + 1));
	float width = (screen.Width() + 1) / scale;
	float height = (screen.Height() + 1) / scale;
	BRect crop(0, 0, width - 1, height - 1);
	crop.OffsetTo(floorf((source.Width() + 1 - width) / 2),
		floorf((source.Height() + 1 - height) / 2));
	view->DrawBitmap(picture, crop, screen, B_FILTER_BITMAP_BILINEAR);
	view->SetDrawingMode(B_OP_ALPHA);
	view->SetBlendingMode(B_CONSTANT_ALPHA, B_ALPHA_OVERLAY);
	view->SetHighColor(0, 0, 0, 64);
	view->FillRect(screen);
	view->Sync();
	scaled->Unlock();
	delete picture;
	sWallpaper = scaled;
	return sWallpaper;
}


/*!	Paints \a rect of \a view with the wallpaper where it lies on the
	screen, or the launcher's navy without one.
*/
static void
DrawWallpaper(BView* view, BRect rect)
{
	BAutolock _(sWallpaperLock);
	BBitmap* wallpaper = Wallpaper();
	if (wallpaper == NULL) {
		view->SetHighColor(renku::kLauncher);
		view->FillRect(rect);
		return;
	}
	BRect source = view->ConvertToScreen(rect);
	BRect screen = BScreen().Frame();
	source.OffsetBy(-screen.left, -screen.top);
	view->DrawBitmap(wallpaper, source, rect);
}


//	#pragma mark - LauncherView


static const char* kRadioPath = "/boot/system/non-packaged/apps/RWorldRadio";
static const char* kTerminalPath = "/boot/system/apps/Terminal";

// the launcher's section labels: muted on navy
static const rgb_color kLauncherMuted = {160, 182, 210, 255};


static BBitmap*
AppIcon(const entry_ref& ref, float size)
{
	BBitmap* icon = new BBitmap(BRect(0, 0, size - 1, size - 1), B_RGBA32);
	status_t status = BNodeInfo::GetTrackerIcon(&ref, icon,
		(icon_size)(int32)size);
	if (status != B_OK) {
		BFile file(&ref, B_READ_ONLY);
		BAppFileInfo info(&file);
		status = info.GetIcon(icon, (icon_size)(int32)size);
	}
	if (status != B_OK) {
		delete icon;
		return NULL;
	}
	return icon;
}


/*!	Whether \a path is an application a person runs (not a server, a
	daemon or a command line tool).
*/
static bool
IsUserApp(const char* path)
{
	return strstr(path, "/apps/") != NULL
		|| strstr(path, "/preferences/") != NULL;
}


LauncherView::LauncherView(BRect frame, bool overlay)
	:
	TouchView(frame, "launcher", B_FOLLOW_ALL),
	fSheetTeam(-1),
	fOverlay(overlay),
	fAppsTop(0),
	fCellWidth(0)
{
	SetViewColor(B_TRANSPARENT_COLOR);
}


LauncherView::~LauncherView()
{
	for (size_t i = 0; i < fEntries.size(); i++)
		delete fEntries[i].icon;
	_FreeRunning();
}


void
LauncherView::AttachedToWindow()
{
	ReloadApps();
}


void
LauncherView::ReloadApps()
{
	for (size_t i = 0; i < fEntries.size(); i++)
		delete fEntries[i].icon;
	fEntries.clear();

	float size = floorf(56 * ShellUnit());
	struct {
		const char* name;
		const char* path;
		renku::Icon fallback;
		rgb_color color;
	} kApps[] = {
		{ "Radio", kRadioPath, renku::kIconRadio, renku::kNavy },
		{ "Terminal", kTerminalPath, renku::kIconTerminal, renku::kGrey },
		{ "Settings", NULL, renku::kIconSettings, renku::kGrey },
	};
	for (size_t i = 0; i < B_COUNT_OF(kApps); i++) {
		Entry entry;
		entry.name = kApps[i].name;
		entry.path = kApps[i].path;
		entry.icon = NULL;
		entry.fallback = kApps[i].fallback;
		entry.color = kApps[i].color;
		entry.team = -1;
		entry.wasRunning = false;
		entry_ref ref;
		if (entry.path != NULL && get_ref_for_path(entry.path, &ref) == B_OK)
			entry.icon = AppIcon(ref, size);
		fEntries.push_back(entry);
	}
	UpdateRunning();
	_Layout();
	Invalidate();
}


void
LauncherView::_FreeRunning()
{
	for (size_t i = 0; i < fRunning.size(); i++)
		delete fRunning[i].icon;
	fRunning.clear();
}


/*!	Looks up the running apps again; redraws when they changed. */
void
LauncherView::UpdateRunning()
{
	BList teams;
	be_roster->GetAppList(&teams);

	std::vector<Running> running;
	for (size_t e = 0; e < fEntries.size(); e++)
		fEntries[e].team = -1;
	for (int32 i = 0; i < teams.CountItems(); i++) {
		team_id team = (team_id)(addr_t)teams.ItemAt(i);
		app_info info;
		if (team == be_app->Team()
			|| be_roster->GetRunningAppInfo(team, &info) != B_OK
			|| (info.flags & B_BACKGROUND_APP) != 0)
			continue;
		BPath path(&info.ref);
		if (path.InitCheck() != B_OK || !IsUserApp(path.Path()))
			continue;

		// one of the three: its icon is marked; any other running app gets
		// an icon of its own after them
		bool entry = false;
		for (size_t e = 0; e < fEntries.size(); e++) {
			if (fEntries[e].path != NULL
				&& strcmp(fEntries[e].path, path.Path()) == 0) {
				fEntries[e].team = team;
				entry = true;
			}
		}
		if (entry)
			continue;
		Running app;
		app.team = team;
		app.name = info.ref.name;
		app.icon = NULL;
		running.push_back(app);
	}

	bool changed = running.size() != fRunning.size();
	for (size_t i = 0; !changed && i < running.size(); i++)
		changed = running[i].team != fRunning[i].team;
	for (size_t e = 0; !changed && e < fEntries.size(); e++)
		changed = (fEntries[e].team >= 0) != fEntries[e].wasRunning;
	for (size_t e = 0; e < fEntries.size(); e++)
		fEntries[e].wasRunning = fEntries[e].team >= 0;
	if (!changed)
		return;

	// keep the icons of apps that still run
	float size = floorf(56 * ShellUnit());
	for (size_t i = 0; i < running.size(); i++) {
		for (size_t j = 0; j < fRunning.size(); j++) {
			if (fRunning[j].team == running[i].team) {
				running[i].icon = fRunning[j].icon;
				fRunning[j].icon = NULL;
			}
		}
		app_info info;
		if (running[i].icon == NULL
			&& be_roster->GetRunningAppInfo(running[i].team, &info) == B_OK)
			running[i].icon = AppIcon(info.ref, size);
	}
	_FreeRunning();
	fRunning = running;
	_Layout();
	Invalidate();
}


void
LauncherView::FrameResized(float width, float height)
{
	_Layout();
	Invalidate();
}


void
LauncherView::_Layout()
{
	float unit = ShellUnit();
	float width = Bounds().Width();
	float padding = 16 * unit;

	fClock.Set(padding, 24 * unit, width - padding, 24 * unit + 100 * unit);
	fAppsTop = fClock.bottom + 16 * unit;
	fCellWidth = floorf((width - 2 * padding) / 4);
}


/*!	Cell \a index of the apps grid, four to a row: the three apps, then
	the other running apps.
*/
BRect
LauncherView::_EntryRect(int32 index)
{
	float unit = ShellUnit();
	float left = 16 * unit + (index % 4) * fCellWidth;
	float top = fAppsTop + renku::SectionHeight() + (index / 4) * 104 * unit;
	return BRect(left, top, left + fCellWidth - 1, top + 96 * unit - 1);
}


float
LauncherView::ContentHeight()
{
	int32 count = fEntries.size() + fRunning.size();
	return _EntryRect(count - 1).bottom + 40 * ShellUnit();
}


static void
DrawLauncherSection(BView* view, float top, float width, const char* label)
{
	float unit = ShellUnit();
	view->SetHighColor(kLauncherMuted);
	renku::SetFont(view, 12, renku::kWeightBold);
	renku::DrawText(view, label, BRect(16 * unit, top + 12 * unit,
		width - 16 * unit, top + renku::SectionHeight() - 4 * unit));
}


void
LauncherView::Draw(BRect updateRect)
{
	float unit = ShellUnit();
	BRect bounds = Bounds();
	DrawWallpaper(this, updateRect);

	// the clock: large and light, the date under it
	BRect clock = fClock.OffsetByCopy(0, -fScroll);
	time_t now = time(NULL);
	struct tm local;
	localtime_r(&now, &local);
	char buffer[64];
	strftime(buffer, sizeof(buffer), "%H:%M", &local);
	SetHighColor(renku::kWhite);
	renku::SetFont(this, 64, renku::kWeightLight);
	DrawString(buffer, BPoint(clock.left,
		clock.top + renku::Ascent(this)));
	strftime(buffer, sizeof(buffer), "%A, %B %e", &local);
	renku::SetFont(this, 17);
	SetHighColor(kLauncherMuted);
	DrawString(buffer, BPoint(clock.left + 2 * unit,
		clock.bottom - 6 * unit));

	DrawLauncherSection(this, fAppsTop - fScroll, bounds.Width(), "APPS");
	for (size_t i = 0; i < fEntries.size(); i++) {
		BRect cell = _EntryRect(i).OffsetByCopy(0, -fScroll);
		if (!cell.Intersects(updateRect))
			continue;
		bool running = fEntries[i].team >= 0;
		renku::DrawLauncherIcon(this, cell, fEntries[i].icon,
			(renku::Icon)fEntries[i].fallback, fEntries[i].color,
			fEntries[i].name.String(), running, IsPressed(cell));
	}
	for (size_t i = 0; i < fRunning.size(); i++) {
		BRect cell = _EntryRect(fEntries.size() + i).OffsetByCopy(0,
			-fScroll);
		if (!cell.Intersects(updateRect))
			continue;
		renku::DrawLauncherIcon(this, cell, fRunning[i].icon,
			renku::kIconApps, renku::kGrey, fRunning[i].name.String(), true,
			IsPressed(cell));
	}

	renku::DrawHomeIndicator(this, renku::kWhite);

	if (fSheetTeam >= 0) {
		// the app's sheet over the dimmed launcher
		renku::DrawScrim(this, Bounds());
		BRect content = renku::DrawSheet(this, _SheetRect(),
			fSheetName.String());
		(void)content;
		renku::DrawButton(this, _QuitRect(), "Quit", renku::kButtonDanger,
			IsPressed(_QuitRect()));
		renku::DrawButton(this, _CancelRect(), "Cancel",
			renku::kButtonNormal, IsPressed(_CancelRect()));
	}
}


BRect
LauncherView::_SheetRect()
{
	float unit = ShellUnit();
	BRect bounds = Bounds();
	return BRect(bounds.left, bounds.bottom - floorf(196 * unit)
		- renku::SafeBottom(), bounds.right, bounds.bottom);
}


BRect
LauncherView::_QuitRect()
{
	float unit = ShellUnit();
	BRect sheet = _SheetRect();
	float top = sheet.top + 60 * unit;
	return BRect(sheet.left + 16 * unit, top, sheet.right - 16 * unit,
		top + 48 * unit - 1);
}


BRect
LauncherView::_CancelRect()
{
	BRect quit = _QuitRect();
	return quit.OffsetByCopy(0, quit.Height() + 1 + 12 * ShellUnit());
}


/*!	A long press on a running app: the sheet that quits it. */
bool
LauncherView::LongPressed(BPoint where)
{
	if (fSheetTeam >= 0)
		return false;
	BPoint content(where.x, where.y + fScroll);
	for (size_t i = 0; i < fEntries.size(); i++) {
		if (fEntries[i].team >= 0 && _EntryRect(i).Contains(content)) {
			fSheetTeam = fEntries[i].team;
			fSheetName = fEntries[i].name;
		}
	}
	for (size_t i = 0; i < fRunning.size(); i++) {
		if (_EntryRect(fEntries.size() + i).Contains(content)) {
			fSheetTeam = fRunning[i].team;
			fSheetName = fRunning[i].name;
		}
	}
	if (fSheetTeam < 0)
		return false;
	Invalidate();
	return true;
}


void
LauncherView::Pulse()
{
	UpdateRunning();
	Invalidate(fClock.OffsetByCopy(0, -fScroll));
}


/*!	Brings \a team to the front, or starts \a path; the home over the apps
	steps aside either way.
*/
void
LauncherView::_Open(team_id team, const char* path)
{
	if (team >= 0) {
		// a minimized window stays down on ActivateApp(): un-minimize the
		// app's windows (scripting, so it works for any app) first
		BMessenger app(NULL, team);
		for (int32 i = 0; i < 8; i++) {
			BMessage restore(B_SET_PROPERTY);
			restore.AddSpecifier("Minimize");
			restore.AddSpecifier("Window", i);
			restore.AddBool("data", false);
			app.SendMessage(&restore, (BHandler*)NULL, 100000);
		}
		be_roster->ActivateApp(team);
	}
	else if (path != NULL) {
		entry_ref ref;
		if (get_ref_for_path(path, &ref) == B_OK)
			be_roster->Launch(&ref);
	}
	if (fOverlay)
		be_app->PostMessage(kMsgHideHome);
}


void
LauncherView::Tapped(BPoint where)
{
	if (fSheetTeam >= 0) {
		// Quit asks the app to quit, as closing its last window would
		if (_QuitRect().Contains(where))
			BMessenger(NULL, fSheetTeam).SendMessage(B_QUIT_REQUESTED);
		fSheetTeam = -1;
		Invalidate();
		return;
	}
	BPoint content(where.x, where.y + fScroll);
	for (size_t i = 0; i < fRunning.size(); i++) {
		if (_EntryRect(fEntries.size() + i).Contains(content)) {
			_Open(fRunning[i].team, NULL);
			return;
		}
	}
	for (size_t i = 0; i < fEntries.size(); i++) {
		if (!_EntryRect(i).Contains(content))
			continue;
		if (fEntries[i].path == NULL)
			be_app->PostMessage(kMsgShowMenu);
		else
			_Open(fEntries[i].team, fEntries[i].path);
		return;
	}
}


//	#pragma mark - TopBarView


// an app's window is on the screen: its own tab is the title then
static bool sAppInFront = false;


/*!	Whether an app (not this shell) shows a window: then that window's tab
	stands where the shell's tab would, and the shell's tab stays away.
*/
static bool
AppWindowShown()
{
	BList teams;
	be_roster->GetAppList(&teams);
	for (int32 i = 0; i < teams.CountItems(); i++) {
		team_id team = (team_id)(addr_t)teams.ItemAt(i);
		app_info info;
		BPath path;
		if (team == be_app->Team()
			|| be_roster->GetRunningAppInfo(team, &info) != B_OK
			|| (info.flags & B_BACKGROUND_APP) != 0
			|| path.SetTo(&info.ref) != B_OK || !IsUserApp(path.Path()))
			continue;
		int32 count = 0;
		int32* tokens = get_token_list(team, &count);
		bool shown = false;
		for (int32 t = 0; tokens != NULL && t < count && !shown; t++) {
			client_window_info* window = get_window_info(tokens[t]);
			if (window == NULL)
				continue;
			shown = !window->is_mini && window->show_hide_level <= 0;
			free(window);
		}
		free(tokens);
		if (shown)
			return true;
	}
	return false;
}


TopBarView::TopBarView(BRect frame)
	:
	BView(frame, "top bar", B_FOLLOW_LEFT_RIGHT | B_FOLLOW_TOP,
		B_WILL_DRAW | B_PULSE_NEEDED),
	fWifiBars(0)
{
	SetViewColor(kBarColor);
}


BRect
TopBarView::_ButtonRect()
{
	// where every screen's tab is
	return renku::YellowTabFrame(kShellTab, false);
}


void
TopBarView::Draw(BRect updateRect)
{
	BRect bounds = Bounds();

	// clock, Wi-Fi and Bluetooth in the right ear; the row under the
	// status bar (if any) belongs to the launcher
	renku::DrawStatusBar(this, BRect(bounds.left, bounds.top, bounds.right,
		renku::StatusBarHeight() - 1), fWifiBars, BluetoothOn());
	if (bounds.bottom >= renku::StatusBarHeight()) {
		DrawWallpaper(this, BRect(bounds.left, renku::StatusBarHeight(),
			bounds.right, bounds.bottom));
	}

	// the menu button: a yellow tab standing on the launcher, below the
	// notch's left ear; not while an app is in front, whose window tab
	// says what is on the screen (one title, not two)
	// the home over the apps always has it
	ShellWindow* window = dynamic_cast<ShellWindow*>(Window());
	bool overlay = window != NULL && window->IsOverlay();
	if (!sAppInFront || overlay) {
		BRect tab = _ButtonRect();
		renku::DrawYellowTab(this, tab.left, tab.bottom, kShellTab, false);
	}
}


void
TopBarView::MouseDown(BPoint where)
{
	SetMouseEventMask(B_POINTER_EVENTS);
}


void
TopBarView::MouseUp(BPoint where)
{
	ShellWindow* window = dynamic_cast<ShellWindow*>(Window());
	bool overlay = window != NULL && window->IsOverlay();
	if ((!sAppInFront || overlay) && _ButtonRect().InsetByCopy(
			-8 * ShellUnit(), -8 * ShellUnit()).Contains(where))
		be_app->PostMessage(kMsgShowMenu);
}


void
TopBarView::Pulse()
{
	static int32 sTicks = 0;
	if (++sTicks % 5 == 1)
		fWireless = CurrentWirelessName(NULL, &fWifiBars);
	// windows come and go without an activation: look again each second
	be_app->PostMessage(kMsgFrontChanged);
	if (sTicks % 10 == 0
		&& !be_roster->IsRunning("application/x-vnd.Be.media-server")) {
		// the media_server sometimes quits right after boot, and with it
		// goes the Bluetooth audio output: bring it back
		// it is a launch_daemon job: a plain BRoster::Launch() of its
		// signature did not bring it back
		BLaunchRoster().Start("x-vnd.Haiku-media_server");
	}
	Invalidate();
}


//	#pragma mark - ShellWindow


/*!	The desktop: the status bar and the launcher under every app. With
	\a overlay the same home floats over the apps instead (the power
	button's wake up).
*/
ShellWindow::ShellWindow(bool overlay)
	:
	BWindow(BScreen().Frame(), overlay ? "Home" : "RenkuMobileLauncher",
		overlay ? B_NO_BORDER_WINDOW_LOOK : kDesktopWindowLook,
		overlay ? B_FLOATING_ALL_WINDOW_FEEL : kDesktopWindowFeel,
		B_NOT_MOVABLE | B_NOT_CLOSABLE | B_NOT_ZOOMABLE | B_NOT_MINIMIZABLE
			| B_NOT_RESIZABLE | B_ASYNCHRONOUS_CONTROLS,
		B_ALL_WORKSPACES),
	fOverlay(overlay)
{
	float barHeight = TopBarHeight();
	BRect bounds = Bounds();
	fTopBar = new TopBarView(BRect(0, 0, bounds.right, barHeight - 1));
	fLauncher = new LauncherView(BRect(0, barHeight, bounds.right,
		bounds.bottom), overlay);
	AddChild(fTopBar);
	AddChild(fLauncher);
	SetPulseRate(1000000);
}


void
ShellWindow::_Place(BRect frame)
{
	MoveTo(frame.LeftTop());
	ResizeTo(frame.Width(), frame.Height());
	float barHeight = TopBarHeight();
	fTopBar->ResizeTo(frame.Width(), barHeight - 1);
	fLauncher->MoveTo(0, barHeight);
	fLauncher->ResizeTo(frame.Width(), frame.Height() - barHeight);
}


void
ShellWindow::ScreenChanged(BRect frame, color_space mode)
{
	_Place(frame);
}


void
ShellWindow::MessageReceived(BMessage* message)
{
	switch (message->what) {
		case kMsgReloadApps:
			fLauncher->ReloadApps();
			break;
		case kMsgHideHome:
			if (!IsHidden())
				Hide();
			break;
		case kMsgFrontChanged:
			fTopBar->Invalidate();
			break;
		default:
			BWindow::MessageReceived(message);
	}
}


bool
ShellWindow::QuitRequested()
{
	if (fOverlay) {
		Hide();
		return false;
	}
	be_app->PostMessage(B_QUIT_REQUESTED);
	return true;
}


//	#pragma mark - Bluetooth


/*!	Bluetooth is on while bluetooth_server runs: it holds the controller's
	device open, and the driver powers the controller while it is open.
	The choice is kept in ~/config/settings/RenkuMobile/bluetooth.
*/
static const char* kBluetoothServer
	= "application/x-vnd.Haiku-bluetooth_server";


static BPath
BluetoothSettingsPath()
{
	BPath path;
	find_directory(B_USER_SETTINGS_DIRECTORY, &path);
	path.Append("RenkuMobile");
	create_directory(path.Path(), 0755);
	path.Append("bluetooth");
	return path;
}


bool
BluetoothOn()
{
	return be_roster->IsRunning(kBluetoothServer);
}


void
SetBluetooth(bool on)
{
	if (on && !BluetoothOn()) {
		static const char* kServers[] = {
			"/boot/system/servers/bluetooth_server",
			"/boot/home/config/non-packaged/servers/bluetooth_server",
		};
		for (size_t i = 0; i < B_COUNT_OF(kServers); i++) {
			entry_ref ref;
			if (get_ref_for_path(kServers[i], &ref) == B_OK
				&& BEntry(&ref).Exists()
				&& be_roster->Launch(&ref) == B_OK)
				break;
		}
	} else if (!on && BluetoothOn())
		BMessenger(kBluetoothServer).SendMessage(B_QUIT_REQUESTED);

	BFile file(BluetoothSettingsPath().Path(),
		B_WRITE_ONLY | B_CREATE_FILE | B_ERASE_FILE);
	file.Write(on ? "on\n" : "off\n", on ? 3 : 4);
}


//	#pragma mark - pointer


/*!	Whether the pointer shows (a debug setting: a touch screen does without
	it). Kept in ~/config/settings/RenkuMobile/pointer, off by default.
*/
static BPath
PointerSettingsPath()
{
	BPath path;
	find_directory(B_USER_SETTINGS_DIRECTORY, &path);
	path.Append("RenkuMobile");
	create_directory(path.Path(), 0755);
	path.Append("pointer");
	return path;
}


bool
PointerShown()
{
	char buffer[4] = {};
	BFile file(PointerSettingsPath().Path(), B_READ_ONLY);
	return file.Read(buffer, 2) == 2 && strncmp(buffer, "on", 2) == 0;
}


/*!	Shows or hides the pointer for every app (app_server's
	AS_SET_POINTER_SHOWN) and keeps the choice.
*/
void
SetPointerShown(bool shown)
{
	BPrivate::AppServerLink link;
	link.StartMessage(AS_SET_POINTER_SHOWN);
	link.Attach<bool>(shown);
	link.Flush();

	BFile file(PointerSettingsPath().Path(),
		B_WRITE_ONLY | B_CREATE_FILE | B_ERASE_FILE);
	file.Write(shown ? "on\n" : "off\n", shown ? 3 : 4);
}


static bool
BluetoothWanted()
{
	char buffer[4] = {};
	BFile file(BluetoothSettingsPath().Path(), B_READ_ONLY);
	return file.Read(buffer, 2) == 2 && strncmp(buffer, "on", 2) == 0;
}


//	#pragma mark - MenuView


MenuView::MenuView(BRect frame)
	:
	TouchView(frame, "menu", B_FOLLOW_ALL)
{
	SetViewColor(B_TRANSPARENT_COLOR);
	fRowHeight = renku::RowHeight();
	fHeaderHeight = PageHeaderHeight();
}


MenuView::~MenuView()
{
	FreeApps(fApps);
}


void
MenuView::AttachedToWindow()
{
	LoadApps(fApps, floorf(32 * ShellUnit()));
	_Build();
}


void
MenuView::_Build()
{
	fRows.clear();
	Row row;
	row.app = -1;
	row.icon = renku::kIconNone;
	row.color = renku::kBlue;

	row.header = true; row.what = 0; row.label = "System";
	fRows.push_back(row);
	row.header = false;
	row.label = "Wi-Fi"; row.what = kMsgShowWifi;
	row.icon = renku::kIconWifi; row.color = renku::kBlue;
	fRows.push_back(row);
	row.label = "Bluetooth"; row.what = kMsgShowBluetooth;
	row.icon = renku::kIconBluetooth; row.color = renku::kNavy;
	fRows.push_back(row);
	row.label = "Terminal"; row.what = kMsgLaunch;
	row.icon = renku::kIconTerminal; row.color = renku::kGrey;
	fRows.push_back(row);
	row.icon = renku::kIconNone;

	row.header = true; row.what = 0; row.label = "Applications";
	fRows.push_back(row);
	row.header = false;
	for (size_t i = 0; i < fApps.size(); i++) {
		if (fApps[i].group != 0)
			continue;
		row.label = fApps[i].name; row.what = kMsgLaunch; row.app = i;
		fRows.push_back(row);
	}

	// of the preference apps only the ones that work on the phone
	static const char* kPreferences[] = { "Backgrounds", "Locale", "Time" };
	row.header = true; row.what = 0; row.app = -1; row.label = "Settings";
	fRows.push_back(row);
	row.header = false;
	row.label = "Display"; row.what = kMsgShowDisplay;
	row.icon = renku::kIconBrightness; row.color = renku::kBlue;
	fRows.push_back(row);
	row.icon = renku::kIconNone;
	for (size_t i = 0; i < fApps.size(); i++) {
		if (fApps[i].group != 1)
			continue;
		bool shown = false;
		for (size_t p = 0; p < B_COUNT_OF(kPreferences); p++)
			shown |= fApps[i].name == kPreferences[p];
		if (!shown)
			continue;
		row.label = fApps[i].name; row.what = kMsgLaunch; row.app = i;
		fRows.push_back(row);
	}

	row.header = true; row.what = 0; row.app = -1; row.label = "Debug";
	fRows.push_back(row);
	row.header = false;
	row.label = "Show pointer"; row.what = kMsgTogglePointer;
	row.icon = renku::kIconPointer; row.color = renku::kGrey;
	fRows.push_back(row);
	row.icon = renku::kIconNone;

	row.header = true; row.what = 0; row.app = -1; row.label = "Power";
	fRows.push_back(row);
	row.header = false;
	row.label = "Restart"; row.what = kMsgReboot;
	row.icon = renku::kIconRestart; row.color = renku::kNavy;
	fRows.push_back(row);
	row.label = "Shut down"; row.what = kMsgShutDown;
	row.icon = renku::kIconPower; row.color = renku::kRed;
	fRows.push_back(row);
}


std::vector<ListItem>
MenuView::_Items()
{
	std::vector<ListItem> items;
	for (size_t i = 0; i < fRows.size(); i++) {
		AddItem(items, fRows[i].header ? kItemSection : kItemRow, i,
			fRows[i].header ? renku::SectionHeight() : fRowHeight);
	}
	return items;
}


float
MenuView::ScrollTop()
{
	return fHeaderHeight;
}


float
MenuView::ContentHeight()
{
	return ItemsHeight(_Items());
}


void
MenuView::Draw(BRect updateRect)
{
	BRect bounds = Bounds();
	SetHighColor(renku::kSurface);
	FillRect(bounds);

	BString wireless;
	bool bluetooth;
	StatusIcons(NULL, &bluetooth, &wireless);

	std::vector<ListItem> items = _Items();
	for (size_t i = 0; i < items.size(); i++) {
		BRect frame = ItemFrame(this, items[i], fHeaderHeight, fScroll);
		if (frame.bottom < fHeaderHeight || !frame.Intersects(updateRect))
			continue;
		const Row& row = fRows[items[i].id];
		if (items[i].kind == kItemSection) {
			renku::DrawSection(this, frame, row.label.String());
			continue;
		}

		renku::Row cell;
		cell.title = row.label.String();
		if (row.app >= 0 && fApps[row.app].icon != NULL)
			cell.bitmap = fApps[row.app].icon;
		else if (row.app >= 0) {
			cell.icon = renku::kIconApps;
			cell.iconColor = renku::kGrey;
		} else {
			cell.icon = (renku::Icon)row.icon;
			cell.iconColor = row.color;
		}
		cell.chevron = row.what == kMsgShowWifi
			|| row.what == kMsgShowBluetooth || row.what == kMsgShowDisplay;
		if (row.what == kMsgShowWifi)
			cell.value = wireless.Length() > 0 ? wireless.String() : "Off";
		else if (row.what == kMsgShowBluetooth)
			cell.value = bluetooth ? "On" : "Off";
		if (row.what == kMsgTogglePointer)
			cell.toggle = PointerShown() ? 1 : 0;
		if (row.what == kMsgShutDown)
			cell.titleColor = renku::kRedText;
		DrawListRow(this, frame, items[i], cell);
	}

	DrawPageHeader(this, "Home", "Menu");
	renku::DrawHomeIndicator(this);
}


void
MenuView::Tapped(BPoint where)
{
	if (where.y < fHeaderHeight) {
		if (OnBackLine(where))
			Window()->PostMessage(kMsgHideMenu);
		return;
	}

	std::vector<ListItem> items = _Items();
	int32 hit = HitItem(items, where, fHeaderHeight, fScroll);
	if (hit < 0)
		return;

	const Row& row = fRows[items[hit].id];
	switch (row.what) {
		case kMsgTogglePointer:
			// a switch: stays on this page
			SetPointerShown(!PointerShown());
			Invalidate();
			return;
		case kMsgLaunch:
			if (row.app >= 0 && fApps[row.app].name == "Locale") {
				// a mobile page instead of the desktop preflet
				be_app->PostMessage(kMsgShowLocale);
			} else if (row.app >= 0)
				be_roster->Launch(&fApps[row.app].ref);
			else
				be_roster->Launch("application/x-vnd.Haiku-Terminal");
			break;
		default:
			be_app->PostMessage(row.what);
			break;
	}
	Window()->PostMessage(kMsgHideMenu);
}


//	#pragma mark - MenuWindow


MenuWindow::MenuWindow(BWindow* shell)
	:
	BWindow(BScreen().Frame(), "RenkuMobileOS", B_NO_BORDER_WINDOW_LOOK,
		B_FLOATING_ALL_WINDOW_FEEL,
		B_NOT_MOVABLE | B_NOT_CLOSABLE | B_NOT_ZOOMABLE | B_NOT_MINIMIZABLE
			| B_NOT_RESIZABLE | B_ASYNCHRONOUS_CONTROLS,
		B_ALL_WORKSPACES),
	fShell(shell)
{
	AddChild(new MenuView(Bounds()));
}


void
MenuWindow::MessageReceived(BMessage* message)
{
	switch (message->what) {
		case kMsgHideMenu:
			Quit();
			break;
		default:
			BWindow::MessageReceived(message);
	}
}


//	#pragma mark - KeyboardView


static const char* kKeyRows[3][4] = {
	{ "1234567890", "qwertyuiop", "asdfghjkl", "zxcvbnm" },
	{ "1234567890", "QWERTYUIOP", "ASDFGHJKL", "ZXCVBNM" },
	{ "1234567890", "-/:;()$&@\"", ".,?!'#%^*+", "=_\\|~<>[]" },
};

enum {
	kSpecialShift = 1,
	kSpecialSymbols,
	kSpecialSpace,
	kSpecialBackspace,
	kSpecialEnter,
};


KeyboardView::KeyboardView(BRect frame, BHandler* target)
	:
	BView(frame, "keyboard", B_FOLLOW_LEFT_RIGHT | B_FOLLOW_BOTTOM,
		B_WILL_DRAW),
	fTarget(target),
	fLayer(0)
{
	SetViewColor(kKeyboardBackground);
}


float
KeyboardView::PreferredHeight(float width)
{
	float unit = ShellUnit();
	return 5 * (44 * unit + 8 * unit) + 8 * unit;
}


const char*
KeyboardView::_Row(int32 row)
{
	return kKeyRows[fLayer][row];
}


BRect
KeyboardView::_KeyRect(int32 row, int32 index, int32 count, float* width)
{
	float unit = ShellUnit();
	float gap = 6 * unit;
	float keyWidth = (Bounds().Width() - gap) / 10 - gap;
	float keyHeight = 44 * unit;
	float rowWidth = count * (keyWidth + gap) - gap;
	float left = (Bounds().Width() - rowWidth) / 2;
	float top = 8 * unit + row * (keyHeight + 8 * unit);
	if (width != NULL)
		*width = keyWidth;
	return BRect(left + index * (keyWidth + gap), top,
		left + index * (keyWidth + gap) + keyWidth, top + keyHeight);
}


/*!	A BeOS key: a bevelled, slightly rounded block with a dark edge under it. */
static void
_DrawKey(BView* view, BRect key, rgb_color color)
{
	float unit = ShellUnit();
	view->SetHighColor(renku::kBevelDark);
	view->FillRoundRect(key.OffsetByCopy(0, unit), 3 * unit, 3 * unit);
	view->SetHighColor(color);
	view->FillRoundRect(key, 3 * unit, 3 * unit);
	renku::StrokeBevel(view, key.InsetByCopy(unit, unit), false,
		tint_color(color, B_LIGHTEN_2_TINT), tint_color(color, B_DARKEN_1_TINT));
}


void
KeyboardView::Draw(BRect updateRect)
{
	float unit = ShellUnit();
	UseFont(this, 20 * unit);
	for (int32 row = 0; row < 4; row++) {
		const char* keys = _Row(row);
		int32 count = strlen(keys);
		for (int32 i = 0; i < count; i++) {
			BRect key = _KeyRect(row, i, count);
			_DrawKey(this, key, kKeyColor);
			char label[2] = { keys[i], 0 };
			SetHighColor(kKeyLabel);
			DrawCentered(this, label, key);
		}
	}

	// bottom row: shift, symbols, space, backspace, enter
	float gap = 6 * unit;
	float keyHeight = 44 * unit;
	float top = 8 * unit + 4 * (keyHeight + 8 * unit);
	float total = Bounds().Width() - 2 * gap;
	const char* labels[] = { fLayer == 1 ? "SHIFT" : "shift",
		fLayer == 2 ? "abc" : "#+=", "space", "del", "join" };
	float widths[] = { 0.15f, 0.15f, 0.36f, 0.15f, 0.19f };
	float left = gap;
	UseFont(this, 15 * unit, true);
	for (int32 i = 0; i < 5; i++) {
		float width = total * widths[i] - gap;
		BRect key(left, top, left + width, top + keyHeight);
		_DrawKey(this, key, i == 4 ? kBeYellow : kKeySpecialColor);
		SetHighColor(i == 4 ? renku::kOnYellow : kKeyLabel);
		DrawCentered(this, labels[i], key);
		left += width + gap;
	}
}


void
KeyboardView::MouseDown(BPoint where)
{
	float unit = ShellUnit();
	BMessage message(kMsgKey);

	for (int32 row = 0; row < 4; row++) {
		const char* keys = _Row(row);
		int32 count = strlen(keys);
		for (int32 i = 0; i < count; i++) {
			BRect key = _KeyRect(row, i, count).InsetByCopy(-3 * unit,
				-4 * unit);
			if (!key.Contains(where))
				continue;
			char text[2] = { keys[i], 0 };
			message.AddString("key", text);
			BMessenger(fTarget).SendMessage(&message);
			if (fLayer == 1) {
				fLayer = 0;
				Invalidate();
			}
			return;
		}
	}

	float gap = 6 * unit;
	float keyHeight = 44 * unit;
	float top = 8 * unit + 4 * (keyHeight + 8 * unit);
	if (where.y < top - 4 * unit)
		return;
	float total = Bounds().Width() - 2 * gap;
	float widths[] = { 0.15f, 0.15f, 0.36f, 0.15f, 0.19f };
	float left = gap;
	for (int32 i = 0; i < 5; i++) {
		float width = total * widths[i] - gap;
		if (where.x >= left - gap / 2 && where.x <= left + width + gap / 2) {
			switch (i) {
				case 0:
					fLayer = fLayer == 1 ? 0 : 1;
					Invalidate();
					return;
				case 1:
					fLayer = fLayer == 2 ? 0 : 2;
					Invalidate();
					return;
				case 2:
					message.AddString("key", " ");
					break;
				case 3:
					message.AddInt32("special", kSpecialBackspace);
					break;
				case 4:
					message.AddInt32("special", kSpecialEnter);
					break;
			}
			BMessenger(fTarget).SendMessage(&message);
			return;
		}
		left += width + gap;
	}
}


//	#pragma mark - WifiView


struct WifiJob {
	BMessenger	target;
	BString		device;
	BString		name;
	BString		password;
};


WifiView::WifiView(BRect frame)
	:
	TouchView(frame, "wifi", B_FOLLOW_ALL),
	fSelected(-1),
	fPasswordMode(false),
	fBusy(false),
	fKeyboard(NULL)
{
	SetViewColor(B_TRANSPARENT_COLOR);
	fRowHeight = renku::RowHeight(true);
	fHeaderHeight = PageHeaderHeight();
}


void
WifiView::AttachedToWindow()
{
	MakeFocus(true);
	BString current = CurrentWirelessName(&fDevice);
	if (fDevice.Length() == 0) {
		fStatus = "No Wi-Fi device found";
		return;
	}
	_SetConnected(current);
	if (current.Length() > 0)
		fStatus.SetToFormat("Connected to %s", current.String());
	else
		fStatus = "Not connected";
	_Scan();
}


/*!	Remembers the network the device is associated with and lists it first,
	marked as connected (also when the last scan did not see it).
*/
void
WifiView::_SetConnected(const BString& name)
{
	// "Wi-Fi" stands for a link whose network name is unknown
	fConnected = name == "Wi-Fi" ? BString() : name;
	if (fConnected.Length() == 0)
		return;

	size_t index = 0;
	while (index < fNetworks.size() && fNetworks[index].name != fConnected)
		index++;
	Network network;
	if (index < fNetworks.size()) {
		network = fNetworks[index];
		fNetworks.erase(fNetworks.begin() + index);
	} else {
		network.name = fConnected;
		network.signal = 0;
		network.secured = true;
	}
	fNetworks.insert(fNetworks.begin(), network);
}


void
WifiView::_Scan()
{
	if (fBusy || fDevice.Length() == 0)
		return;
	fBusy = true;
	fStatus = "Scanning...";
	Invalidate();

	WifiJob* job = new WifiJob;
	job->target = BMessenger(this);
	job->device = fDevice;
	thread_id thread = spawn_thread(_ScanThread, "wifi scan",
		B_NORMAL_PRIORITY, job);
	if (thread < 0) {
		delete job;
		fBusy = false;
		return;
	}
	resume_thread(thread);
}


status_t
WifiView::_ScanThread(void* data)
{
	WifiJob* job = (WifiJob*)data;
	BNetworkDevice device(job->device.String());
	BMessage reply(kMsgScanDone);
	status_t status = device.Scan(true, true);

	wireless_network* networks = NULL;
	uint32 count = 0;
	if (device.GetNetworks(networks, count) == B_OK) {
		for (uint32 i = 0; i < count; i++) {
			if (networks[i].name[0] == '\0')
				continue;
			reply.AddString("name", networks[i].name);
			reply.AddUInt8("signal", networks[i].signal_strength);
			reply.AddBool("secured",
				networks[i].authentication_mode != B_NETWORK_AUTHENTICATION_NONE);
		}
		delete[] networks;
		status = B_OK;
	}
	reply.AddInt32("status", status);
	job->target.SendMessage(&reply);
	delete job;
	return B_OK;
}


void
WifiView::_Join()
{
	if (fBusy || fSelected < 0 || fSelected >= (int32)fNetworks.size())
		return;
	fBusy = true;
	fStatus.SetToFormat("Joining %s...", fNetworks[fSelected].name.String());
	_SetPasswordMode(false);

	WifiJob* job = new WifiJob;
	job->target = BMessenger(this);
	job->device = fDevice;
	job->name = fNetworks[fSelected].name;
	job->password = fPassword;
	thread_id thread = spawn_thread(_JoinThread, "wifi join",
		B_NORMAL_PRIORITY, job);
	if (thread < 0) {
		delete job;
		fBusy = false;
		return;
	}
	resume_thread(thread);
}


status_t
WifiView::_JoinThread(void* data)
{
	WifiJob* job = (WifiJob*)data;
	BNetworkDevice device(job->device.String());
	status_t status = device.JoinNetwork(job->name.String(),
		job->password.Length() > 0 ? job->password.String() : NULL);
	BMessage reply(kMsgJoinDone);
	reply.AddInt32("status", status);
	reply.AddString("name", job->name);
	job->target.SendMessage(&reply);
	delete job;
	return B_OK;
}


void
WifiView::_SetPasswordMode(bool on)
{
	fPasswordMode = on;
	if (on && fKeyboard == NULL) {
		float height = KeyboardView::PreferredHeight(Bounds().Width());
		BRect frame = Bounds();
		frame.top = frame.bottom - height;
		fKeyboard = new KeyboardView(frame, this);
		AddChild(fKeyboard);
	} else if (!on && fKeyboard != NULL) {
		fKeyboard->RemoveSelf();
		delete fKeyboard;
		fKeyboard = NULL;
	}
	Invalidate();
}


void
WifiView::MessageReceived(BMessage* message)
{
	switch (message->what) {
		case kMsgScanDone:
		{
			fBusy = false;
			fNetworks.clear();
			const char* name;
			for (int32 i = 0; message->FindString("name", i, &name) == B_OK;
					i++) {
				Network network;
				network.name = name;
				network.signal = message->GetUInt8("signal", i, 0);
				network.secured = message->GetBool("secured", i, true);
				bool duplicate = false;
				for (size_t j = 0; j < fNetworks.size(); j++) {
					if (fNetworks[j].name == network.name) {
						duplicate = true;
						fNetworks[j].signal = std::max(fNetworks[j].signal,
							network.signal);
					}
				}
				if (!duplicate)
					fNetworks.push_back(network);
			}
			std::sort(fNetworks.begin(), fNetworks.end(),
				[](const Network& a, const Network& b) {
					return a.signal > b.signal;
				});
			BString current = CurrentWirelessName();
			_SetConnected(current);
			if (current.Length() > 0)
				fStatus.SetToFormat("Connected to %s", current.String());
			else if (fNetworks.empty())
				fStatus = "No networks found";
			else
				fStatus = "Choose a network";
			Invalidate();
			break;
		}
		case kMsgJoinDone:
		{
			fBusy = false;
			status_t status = message->GetInt32("status", B_ERROR);
			const char* name = message->GetString("name", "");
			if (status == B_OK) {
				fStatus.SetToFormat("Connected to %s", name);
				_SetConnected(name);
			} else
				fStatus.SetToFormat("Could not join %s: %s", name,
					strerror(status));
			fPassword = "";
			Invalidate();
			break;
		}
		case kMsgKey:
		{
			const char* key;
			if (message->FindString("key", &key) == B_OK)
				fPassword << key;
			int32 special = message->GetInt32("special", 0);
			if (special == kSpecialBackspace && fPassword.Length() > 0)
				fPassword.Truncate(fPassword.CountChars() - 1);
			else if (special == kSpecialEnter)
				_Join();
			Invalidate();
			break;
		}
		default:
			TouchView::MessageReceived(message);
	}
}


void
WifiView::KeyDown(const char* bytes, int32 numBytes)
{
	if (!fPasswordMode) {
		BView::KeyDown(bytes, numBytes);
		return;
	}
	if (bytes[0] == B_BACKSPACE) {
		if (fPassword.Length() > 0)
			fPassword.Truncate(fPassword.CountChars() - 1);
	} else if (bytes[0] == B_ENTER)
		_Join();
	else if (bytes[0] == B_ESCAPE)
		_SetPasswordMode(false);
	else if ((uint8)bytes[0] >= 0x20)
		fPassword.Append(bytes, numBytes);
	Invalidate();
}


float
WifiView::ScrollTop()
{
	return fHeaderHeight;
}


/*!	The list: the status line, the networks, and "Scan again" closing the
	group. Row ids are network indices; -1 is the scan row.
*/
std::vector<ListItem>
WifiView::_Items()
{
	std::vector<ListItem> items;
	AddItem(items, kItemCaption, 0, floorf(36 * ShellUnit()));
	if (fDevice.Length() == 0)
		return items;
	AddItem(items, kItemSection, 0, renku::SectionHeight());
	for (size_t i = 0; i < fNetworks.size(); i++)
		AddItem(items, kItemRow, i, fRowHeight);
	AddItem(items, kItemRow, -1, renku::RowHeight());
	return items;
}


float
WifiView::ContentHeight()
{
	return ItemsHeight(_Items());
}


/*!	The password sheet, standing on the keyboard. */
BRect
WifiView::_SheetFrame()
{
	float unit = ShellUnit();
	BRect bounds = Bounds();
	float bottom = fKeyboard != NULL ? fKeyboard->Frame().top - 1
		: bounds.bottom;
	return BRect(0, bottom - floorf(196 * unit), bounds.right, bottom);
}


/*!	Where the field and the two buttons of the sheet go. */
static void
SheetParts(BRect content, BRect* field, BRect* cancel, BRect* join)
{
	float unit = ShellUnit();
	*field = BRect(content.left, content.top, content.right,
		content.top + floorf(48 * unit));
	float top = field->bottom + 16 * unit;
	float half = (content.Width() - 12 * unit) / 2;
	*cancel = BRect(content.left, top, content.left + half,
		top + floorf(48 * unit));
	*join = BRect(cancel->right + 12 * unit, top, content.right,
		cancel->bottom);
}


void
WifiView::Draw(BRect updateRect)
{
	BRect bounds = Bounds();
	SetHighColor(renku::kSurface);
	FillRect(bounds);

	BString status = fStatus;
	if (fDevice.Length() > 0)
		status << "  (" << fDevice << ")";

	int32 currentBars = 0;
	if (fConnected.Length() > 0)
		StatusIcons(&currentBars, NULL);

	std::vector<ListItem> items = _Items();
	for (size_t i = 0; i < items.size(); i++) {
		BRect frame = ItemFrame(this, items[i], fHeaderHeight, fScroll);
		if (frame.bottom < fHeaderHeight || !frame.Intersects(updateRect))
			continue;
		if (items[i].kind == kItemCaption) {
			DrawCaption(this, frame, status.String());
			continue;
		}
		if (items[i].kind == kItemSection) {
			renku::DrawSection(this, frame, "Networks");
			continue;
		}

		renku::Row row;
		if (items[i].id < 0) {
			row.title = fBusy ? "Working..." : "Scan again";
			row.link = true;
			DrawListRow(this, frame, items[i], row);
			continue;
		}
		const Network& network = fNetworks[items[i].id];
		bool connected = fConnected.Length() > 0
			&& network.name == fConnected;
		row.title = network.name.String();
		row.subtitle = connected ? "Connected"
			: network.secured ? "Secured" : "Open";
		row.icon = renku::kIconWifi;
		row.iconColor = renku::kBlue;
		row.iconLevel = connected
			? std::max(WifiBars(network.signal), currentBars)
			: WifiBars(network.signal);
		row.selected = connected;
		DrawListRow(this, frame, items[i], row);
	}

	DrawPageHeader(this, "Menu", "Wi-Fi");

	if (fPasswordMode && fSelected >= 0) {
		BRect sheet = _SheetFrame();
		renku::DrawScrim(this, BRect(0, 0, bounds.right, sheet.top - 1));
		BString title;
		title.SetToFormat("Password for %s",
			fNetworks[fSelected].name.String());
		BRect content = renku::DrawSheet(this, sheet, title.String());
		BRect field, cancel, join;
		SheetParts(content, &field, &cancel, &join);

		// all but the last character hidden
		BString shown;
		for (int32 i = 0; i < fPassword.CountChars() - 1; i++)
			shown << "*";
		if (fPassword.Length() > 0)
			shown << fPassword.String() + fPassword.Length() - 1;
		renku::DrawField(this, field, shown.String(), "Password", true);
		renku::DrawButton(this, cancel, "Cancel", renku::kButtonNormal,
			IsPressed(cancel));
		renku::DrawButton(this, join, "Join", renku::kButtonPrimary,
			IsPressed(join));
	} else
		renku::DrawHomeIndicator(this);
}


void
WifiView::Tapped(BPoint where)
{
	if (fPasswordMode) {
		BRect sheet = _SheetFrame();
		if (where.y < sheet.top) {
			// the scrim: put the sheet away
			fPassword = "";
			_SetPasswordMode(false);
			return;
		}
		BRect content = sheet.InsetByCopy(kPageMargin * ShellUnit(), 0);
		content.top = sheet.top + 60 * ShellUnit();
		BRect field, cancel, join;
		SheetParts(content, &field, &cancel, &join);
		if (cancel.Contains(where)) {
			fPassword = "";
			_SetPasswordMode(false);
		} else if (join.Contains(where))
			_Join();
		return;
	}

	if (OnBackLine(where)) {
		Window()->PostMessage(kMsgHideWifi);
		be_app->PostMessage(kMsgShowMenu);
		return;
	}
	if (where.y < fHeaderHeight)
		return;

	std::vector<ListItem> items = _Items();
	int32 hit = HitItem(items, where, fHeaderHeight, fScroll);
	if (hit < 0)
		return;
	int32 index = items[hit].id;
	if (index < 0) {
		_Scan();
		return;
	}
	if (index >= (int32)fNetworks.size() || fBusy)
		return;
	if (fConnected.Length() > 0 && fNetworks[index].name == fConnected)
		return;

	fSelected = index;
	fPassword = "";
	if (fNetworks[index].secured)
		_SetPasswordMode(true);
	else
		_Join();
}


//	#pragma mark - WifiWindow


WifiWindow::WifiWindow()
	:
	BWindow(BScreen().Frame(), "Wi-Fi", B_NO_BORDER_WINDOW_LOOK,
		B_FLOATING_ALL_WINDOW_FEEL,
		B_NOT_MOVABLE | B_NOT_CLOSABLE | B_NOT_ZOOMABLE | B_NOT_MINIMIZABLE
			| B_NOT_RESIZABLE | B_ASYNCHRONOUS_CONTROLS,
		B_ALL_WORKSPACES)
{
	AddChild(new WifiView(Bounds()));
}


void
WifiWindow::MessageReceived(BMessage* message)
{
	switch (message->what) {
		case kMsgHideWifi:
			Quit();
			break;
		default:
			BWindow::MessageReceived(message);
	}
}


//	#pragma mark - BluetoothView


/*!	The Bluetooth page: the on/off switch, a search for headphones and
	speakers, and the device the system sound goes to. The work is done by
	the btaudio tool (bt_a2dp media add-on), run in a thread.
*/
static const char* kBtAudio = "/boot/system/bin/btaudio";


struct BluetoothJob {
	BMessenger	target;
	BString		command;
};


static BPath
BluetoothNamesPath()
{
	BPath path = BluetoothSettingsPath();
	path.GetParent(&path);
	path.Append("bluetooth_names");
	return path;
}


static bool
IsAddress(const char* text)
{
	// XX:XX:XX:XX:XX:XX
	for (int i = 0; i < 17; i++) {
		if (i % 3 == 2) {
			if (text[i] != ':')
				return false;
		} else if (!isxdigit((unsigned char)text[i]))
			return false;
	}
	return true;
}


BluetoothView::BluetoothView(BRect frame)
	:
	TouchView(frame, "bluetooth", B_FOLLOW_ALL),
	fBusy(false)
{
	SetViewColor(B_TRANSPARENT_COLOR);
	fRowHeight = renku::RowHeight(true);
	fHeaderHeight = PageHeaderHeight();
}


void
BluetoothView::AttachedToWindow()
{
	MakeFocus(true);
	_LoadNames();
	if (BluetoothOn()) {
		fStatus = "Checking...";
		_Run("status");
	} else
		fStatus = "Bluetooth is off";
}


void
BluetoothView::_LoadNames()
{
	FILE* file = fopen(BluetoothNamesPath().Path(), "r");
	if (file == NULL)
		return;
	char line[256];
	while (fgets(line, sizeof(line), file) != NULL) {
		line[strcspn(line, "\n")] = '\0';
		if (strlen(line) < 19 || !IsAddress(line))
			continue;
		// a failed name request was once stored as "#CommandFailed#..."
		if (line[18] == '#')
			continue;
		Device device;
		device.address.SetTo(line, 17);
		device.name = line + 18;
		device.audio = true;
		fKnown.push_back(device);
	}
	fclose(file);
}


void
BluetoothView::_SaveNames()
{
	FILE* file = fopen(BluetoothNamesPath().Path(), "w");
	if (file == NULL)
		return;
	for (size_t i = 0; i < fKnown.size(); i++) {
		fprintf(file, "%s %s\n", fKnown[i].address.String(),
			fKnown[i].name.String());
	}
	fclose(file);
}


BString
BluetoothView::_NameOf(const BString& address)
{
	for (size_t i = 0; i < fDevices.size(); i++) {
		if (fDevices[i].address == address && fDevices[i].name.Length() > 0)
			return fDevices[i].name;
	}
	for (size_t i = 0; i < fKnown.size(); i++) {
		if (fKnown[i].address == address)
			return fKnown[i].name;
	}
	return address;
}


void
BluetoothView::_Run(const char* command)
{
	if (fBusy)
		return;
	fBusy = true;
	BluetoothJob* job = new BluetoothJob;
	job->target = BMessenger(this);
	job->command = command;
	thread_id thread = spawn_thread(_RunThread, "bluetooth job",
		B_NORMAL_PRIORITY, job);
	if (thread < 0) {
		delete job;
		fBusy = false;
		return;
	}
	resume_thread(thread);
	Invalidate();
}


status_t
BluetoothView::_RunThread(void* data)
{
	BluetoothJob* job = (BluetoothJob*)data;
	BString shell;
	shell.SetToFormat("%s %s 2>&1", kBtAudio, job->command.String());
	if (job->command.StartsWith("use ") || job->command == "forget") {
		// connecting takes a moment: report the state after it
		shell << "; sleep 4; " << kBtAudio << " status 2>&1";
	}

	BString output;
	FILE* pipe = popen(shell.String(), "r");
	if (pipe != NULL) {
		char buffer[512];
		size_t size;
		while ((size = fread(buffer, 1, sizeof(buffer), pipe)) > 0)
			output.Append(buffer, size);
		pclose(pipe);
	} else
		output = "btaudio: cannot run";

	BMessage reply(kMsgBluetoothDone);
	reply.AddString("command", job->command);
	reply.AddString("output", output);
	job->target.SendMessage(&reply);
	delete job;
	return B_OK;
}


void
BluetoothView::_Parse(const char* command, const char* output)
{
	bool scan = strncmp(command, "scan", 4) == 0;
	if (scan)
		fDevices.clear();
	BString error;
	bool nothing = false;

	BString all(output);
	int32 start = 0;
	while (start < all.Length()) {
		int32 end = all.FindFirst('\n', start);
		if (end < 0)
			end = all.Length();
		BString line;
		all.CopyInto(line, start, end - start);
		start = end + 1;

		if (line.StartsWith("device: ")) {
			fCurrent = line.String() + 8;
			if (fCurrent == "none")
				fCurrent = "";
		} else if (line.StartsWith("state: "))
			fState = line.String() + 7;
		else if (line.StartsWith("btaudio: "))
			error = line.String() + 9;
		else if (line == "nothing found")
			nothing = true;
		else if (line.StartsWith("name ") && line.Length() > 23
			&& IsAddress(line.String() + 5)) {
			BString address(line.String() + 5, 17);
			BString name(line.String() + 23);
			if (name[0] == '#')
				continue;
			for (size_t i = 0; i < fDevices.size(); i++) {
				if (fDevices[i].address == address)
					fDevices[i].name = name;
			}
			bool known = false;
			for (size_t i = 0; i < fKnown.size(); i++) {
				if (fKnown[i].address == address) {
					fKnown[i].name = name;
					known = true;
				}
			}
			if (!known) {
				Device device;
				device.address = address;
				device.name = name;
				device.audio = true;
				fKnown.push_back(device);
			}
			_SaveNames();
		} else if (line.Length() >= 17 && IsAddress(line.String())) {
			Device device;
			device.address.SetTo(line.String(), 17);
			device.audio = line.EndsWith("audio");
			fDevices.push_back(device);
		}
	}

	// audio devices first
	std::stable_sort(fDevices.begin(), fDevices.end(),
		[](const Device& a, const Device& b) {
			return a.audio && !b.audio;
		});

	if (error.Length() > 0)
		fStatus = error;
	else if (scan && nothing)
		fStatus = "Nothing found: is it in pairing mode?";
	else if (fCurrent.Length() > 0) {
		fStatus = "Sound: ";
		fStatus << _NameOf(fCurrent);
		if (fState.Length() > 0)
			fStatus << " (" << fState << ")";
	} else
		fStatus = "Sound: this phone";
}


void
BluetoothView::MessageReceived(BMessage* message)
{
	switch (message->what) {
		case kMsgBluetoothDone:
			fBusy = false;
			_Parse(message->GetString("command", ""),
				message->GetString("output", ""));
			Invalidate();
			break;
		default:
			TouchView::MessageReceived(message);
	}
}


/*!	The device rows, after the switch and the search row: the device the
	sound goes to, the devices found, then the ones seen before (they can be
	connected to without a search, when they are not in pairing mode).
*/
std::vector<BluetoothView::Device>
BluetoothView::_Rows()
{
	std::vector<Device> rows;
	if (fCurrent.Length() > 0) {
		Device current;
		current.address = fCurrent;
		current.name = _NameOf(fCurrent);
		current.audio = true;
		rows.push_back(current);
	}
	for (size_t i = 0; i < fDevices.size(); i++) {
		if (fDevices[i].address != fCurrent)
			rows.push_back(fDevices[i]);
	}
	for (size_t i = 0; i < fKnown.size(); i++) {
		bool listed = false;
		for (size_t j = 0; j < rows.size(); j++) {
			if (rows[j].address == fKnown[i].address)
				listed = true;
		}
		if (!listed)
			rows.push_back(fKnown[i]);
	}
	return rows;
}


void
BluetoothView::Pulse()
{
	// the connection is made by bt_a2dp in its own time: show its state
	// (read the state file: starting btaudio every few seconds costs the
	// single CPU more than the audio stream can spare)
	static int32 sTicks = 0;
	if (++sTicks % 4 != 0 || fBusy || !BluetoothOn())
		return;
	FILE* file = fopen("/tmp/bt_audio.state", "r");
	if (file == NULL)
		return;
	char line[256];
	BString state;
	if (fgets(line, sizeof(line), file) != NULL) {
		state = line;
		state.RemoveAll("\n");
	}
	fclose(file);
	if (state != fState) {
		fState = state;
		_Run("status");
	}
}


float
BluetoothView::ScrollTop()
{
	return fHeaderHeight;
}


/*!	The list: the status line, the switch, and while on the devices with
	"Search for devices" closing their group. Row ids: 0 the switch, 1 the
	search, 2 and up the devices of _Rows(). Sections: 0 none, 1 devices.
*/
std::vector<ListItem>
BluetoothView::_Items()
{
	float unit = ShellUnit();
	std::vector<ListItem> items;
	AddItem(items, kItemCaption, 0, floorf(36 * unit));
	AddItem(items, kItemRow, 0, renku::RowHeight());
	if (!BluetoothOn())
		return items;
	AddItem(items, kItemSection, 1, renku::SectionHeight());
	size_t count = _Rows().size();
	for (size_t i = 0; i < count; i++)
		AddItem(items, kItemRow, i + 2, fRowHeight);
	AddItem(items, kItemRow, 1, renku::RowHeight());
	return items;
}


float
BluetoothView::ContentHeight()
{
	return ItemsHeight(_Items());
}


void
BluetoothView::Draw(BRect updateRect)
{
	BRect bounds = Bounds();
	SetHighColor(renku::kSurface);
	FillRect(bounds);

	bool on = BluetoothOn();
	std::vector<Device> rows = _Rows();
	std::vector<ListItem> items = _Items();

	for (size_t i = 0; i < items.size(); i++) {
		BRect frame = ItemFrame(this, items[i], fHeaderHeight, fScroll);
		if (frame.bottom < fHeaderHeight || !frame.Intersects(updateRect))
			continue;
		if (items[i].kind == kItemCaption) {
			DrawCaption(this, frame, fStatus.String());
			continue;
		}
		if (items[i].kind == kItemSection) {
			renku::DrawSection(this, frame, "Devices");
			continue;
		}

		renku::Row row;
		int32 id = items[i].id;
		if (id == 0) {
			row.title = "Bluetooth";
			row.icon = renku::kIconBluetooth;
			row.iconColor = renku::kNavy;
			row.toggle = on ? 1 : 0;
			DrawListRow(this, frame, items[i], row);
			continue;
		}
		if (id == 1) {
			row.title = fBusy ? "Working..." : "Search for devices";
			row.link = true;
			DrawListRow(this, frame, items[i], row);
			continue;
		}

		const Device& device = rows[id - 2];
		bool current = device.address == fCurrent;
		BString name = device.name.Length() > 0 ? device.name
			: _NameOf(device.address);
		BString detail;
		if (current && fState.StartsWith("streaming"))
			detail << "Playing - tap to stop";
		else if (current)
			detail << "Not connected yet - tap to stop trying";
		else
			detail << (device.audio ? "Audio" : "Other") << "  "
				<< device.address;
		row.title = name.String();
		row.subtitle = detail.String();
		row.icon = device.audio ? renku::kIconHeadphones
			: renku::kIconBluetooth;
		row.iconColor = device.audio ? renku::kBlue : renku::kGrey;
		row.selected = current;
		DrawListRow(this, frame, items[i], row);
	}

	DrawPageHeader(this, "Menu", "Bluetooth");
	renku::DrawHomeIndicator(this);
}


void
BluetoothView::Tapped(BPoint where)
{
	if (OnBackLine(where)) {
		Window()->PostMessage(kMsgHideBluetooth);
		be_app->PostMessage(kMsgShowMenu);
		return;
	}
	if (where.y < fHeaderHeight)
		return;

	std::vector<ListItem> items = _Items();
	int32 hit = HitItem(items, where, fHeaderHeight, fScroll);
	if (hit < 0)
		return;
	int32 index = items[hit].id;
	if (index == 0) {
		bool on = !BluetoothOn();
		SetBluetooth(on);
		// the server takes a moment to start or quit
		for (int i = 0; i < 20; i++) {
			snooze(100000);
			if (BluetoothOn() == on)
				break;
		}
		fDevices.clear();
		fStatus = on ? "Bluetooth is on" : "Bluetooth is off";
		Invalidate();
		return;
	}
	if (!BluetoothOn() || fBusy)
		return;
	if (index == 1) {
		fStatus = "Searching: put the headphones in pairing mode";
		_Run("scan 10");
		return;
	}

	index -= 2;
	std::vector<Device> rows = _Rows();
	if (index < 0 || index >= (int32)rows.size())
		return;
	BString address = rows[index].address;

	if (address == fCurrent) {
		fStatus = "Sound back to this phone...";
		_Run("forget");
	} else {
		fStatus.SetToFormat("Connecting to %s...", _NameOf(address).String());
		BString command("use ");
		command << address;
		_Run(command.String());
	}
}


//	#pragma mark - BluetoothWindow


BluetoothWindow::BluetoothWindow()
	:
	BWindow(BScreen().Frame(), "Bluetooth", B_NO_BORDER_WINDOW_LOOK,
		B_FLOATING_ALL_WINDOW_FEEL,
		B_NOT_MOVABLE | B_NOT_CLOSABLE | B_NOT_ZOOMABLE | B_NOT_MINIMIZABLE
			| B_NOT_RESIZABLE | B_ASYNCHRONOUS_CONTROLS,
		B_ALL_WORKSPACES)
{
	AddChild(new BluetoothView(Bounds()));
	SetPulseRate(500000);
}


void
BluetoothWindow::MessageReceived(BMessage* message)
{
	switch (message->what) {
		case kMsgHideBluetooth:
			Quit();
			break;
		default:
			BWindow::MessageReceived(message);
	}
}


//	#pragma mark - LocaleView


LocaleView::LocaleView(BRect frame)
	:
	TouchView(frame, "locale", B_FOLLOW_ALL),
	fPage(kPageMain)
{
	SetViewColor(B_TRANSPARENT_COLOR);
	fHeaderHeight = PageHeaderHeight();
	_LoadChoices();
}


static bool
ChoiceBefore(const BString& a, const BString& b)
{
	return a.ICompare(b) < 0;
}


/*!	The languages (codes without a country), named in their own tongue,
	and the regions (language_COUNTRY: the formats of that country).
*/
void
LocaleView::_LoadChoices()
{
	BMessage available;
	BLocaleRoster::Default()->GetAvailableLanguages(&available);
	const char* code;
	for (int32 i = 0; available.FindString("language", i, &code) == B_OK;
			i++) {
		BLanguage language(code);
		Choice choice;
		choice.code = code;
		if (strchr(code, '_') == NULL) {
			language.GetNativeName(choice.name);
			language.GetName(choice.detail);
			if (choice.name.Length() == 0)
				continue;
			fLanguages.push_back(choice);
		} else if (language.CountryCode() != NULL) {
			BCountry country(language.CountryCode());
			country.GetName(choice.name);
			BString languageName;
			BLanguage(language.Code()).GetName(languageName);
			choice.detail << languageName << "  " << code;
			if (choice.name.Length() == 0)
				continue;
			fRegions.push_back(choice);
		}
	}
	std::sort(fLanguages.begin(), fLanguages.end(),
		[](const Choice& a, const Choice& b) {
			return ChoiceBefore(a.name, b.name); });
	std::sort(fRegions.begin(), fRegions.end(),
		[](const Choice& a, const Choice& b) {
			int order = a.name.ICompare(b.name);
			return order != 0 ? order < 0 : ChoiceBefore(a.detail, b.detail);
		});
}


BString
LocaleView::_CurrentLanguage()
{
	BMessage preferred;
	BLocaleRoster::Default()->GetPreferredLanguages(&preferred);
	const char* code;
	if (preferred.FindString("language", &code) != B_OK)
		code = "en";
	return code;
}


BString
LocaleView::_CurrentRegion()
{
	BFormattingConventions conventions;
	BLocale::Default()->GetFormattingConventions(&conventions);
	return conventions.ID();
}


bool
LocaleView::_Use24Hour()
{
	BFormattingConventions conventions;
	BLocale::Default()->GetFormattingConventions(&conventions);
	return conventions.Use24HourClock();
}


/*!	Now, written as the formats write it. */
BString
LocaleView::_Example()
{
	BString date, time;
	BDateFormat().Format(date, ::time(NULL), B_LONG_DATE_FORMAT);
	BTimeFormat().Format(time, ::time(NULL), B_SHORT_TIME_FORMAT);
	BString text;
	text << date << "  " << time;
	return text;
}


void
LocaleView::_Show(int32 page)
{
	fPage = page;
	fScroll = 0;
	Invalidate();
}


float
LocaleView::ScrollTop()
{
	return fHeaderHeight;
}


/*!	Main: the example caption, then rows 0 language, 1 region, 2 the
	24-hour switch. A picker: one row per choice (ids from 0).
*/
std::vector<ListItem>
LocaleView::_Items()
{
	float unit = ShellUnit();
	std::vector<ListItem> items;
	if (fPage == kPageMain) {
		AddItem(items, kItemCaption, 0, floorf(36 * unit));
		AddItem(items, kItemRow, 0, renku::RowHeight(true));
		AddItem(items, kItemRow, 1, renku::RowHeight(true));
		AddItem(items, kItemSection, 0, renku::SectionHeight());
		AddItem(items, kItemRow, 2, renku::RowHeight());
		return items;
	}
	size_t count = fPage == kPageLanguage ? fLanguages.size()
		: fRegions.size();
	AddItem(items, kItemCaption, 0, floorf(36 * unit));
	for (size_t i = 0; i < count; i++)
		AddItem(items, kItemRow, i, renku::RowHeight(true));
	return items;
}


float
LocaleView::ContentHeight()
{
	return ItemsHeight(_Items());
}


void
LocaleView::Draw(BRect updateRect)
{
	BRect bounds = Bounds();
	SetHighColor(renku::kSurface);
	FillRect(bounds);

	BString language = _CurrentLanguage();
	BString region = _CurrentRegion();
	std::vector<ListItem> items = _Items();
	for (size_t i = 0; i < items.size(); i++) {
		BRect frame = ItemFrame(this, items[i], fHeaderHeight, fScroll);
		if (frame.bottom < fHeaderHeight || !frame.Intersects(updateRect))
			continue;
		if (items[i].kind == kItemCaption) {
			DrawCaption(this, frame, fPage == kPageMain ? _Example().String()
				: fPage == kPageLanguage ? "The language apps speak"
				: "Dates, times and numbers as written in");
			continue;
		}
		if (items[i].kind == kItemSection) {
			renku::DrawSection(this, frame, "Time");
			continue;
		}

		renku::Row row;
		BString title, subtitle;
		int32 id = items[i].id;
		if (fPage == kPageMain) {
			if (id == 2) {
				row.title = "24-hour clock";
				row.icon = renku::kIconClock;
				row.iconColor = renku::kGrey;
				row.toggle = _Use24Hour() ? 1 : 0;
				DrawListRow(this, frame, items[i], row);
				continue;
			}
			if (id == 0) {
				BLanguage(language.String()).GetNativeName(subtitle);
				title = "Language";
				row.icon = renku::kIconGlobe;
				row.iconColor = renku::kBlue;
			} else {
				BLanguage formats(region.String());
				if (formats.CountryCode() != NULL)
					BCountry(formats.CountryCode()).GetName(subtitle);
				subtitle << "  " << region;
				title = "Region";
				row.icon = renku::kIconClock;
				row.iconColor = renku::kNavy;
			}
			row.title = title.String();
			row.subtitle = subtitle.String();
			row.chevron = true;
			DrawListRow(this, frame, items[i], row);
			continue;
		}

		const Choice& choice = fPage == kPageLanguage ? fLanguages[id]
			: fRegions[id];
		row.title = choice.name.String();
		row.subtitle = choice.detail.String();
		row.selected = choice.code == (fPage == kPageLanguage ? language
			: region);
		DrawListRow(this, frame, items[i], row);
	}

	DrawPageHeader(this, fPage == kPageMain ? "Menu" : "Locale",
		fPage == kPageMain ? "Locale" : fPage == kPageLanguage ? "Language"
			: "Region");
	renku::DrawHomeIndicator(this);
}


void
LocaleView::Tapped(BPoint where)
{
	if (OnBackLine(where)) {
		if (fPage != kPageMain) {
			_Show(kPageMain);
			return;
		}
		Window()->PostMessage(kMsgHideLocale);
		be_app->PostMessage(kMsgShowMenu);
		return;
	}
	if (where.y < fHeaderHeight)
		return;

	std::vector<ListItem> items = _Items();
	int32 hit = HitItem(items, where, fHeaderHeight, fScroll);
	if (hit < 0)
		return;
	int32 id = items[hit].id;
	BPrivate::MutableLocaleRoster* roster
		= BPrivate::MutableLocaleRoster::Default();

	if (fPage == kPageMain) {
		if (id == 0)
			_Show(kPageLanguage);
		else if (id == 1)
			_Show(kPageRegion);
		else {
			BFormattingConventions conventions;
			BLocale::Default()->GetFormattingConventions(&conventions);
			conventions.SetExplicitUse24HourClock(!_Use24Hour());
			roster->SetDefaultFormattingConventions(conventions);
			Invalidate();
		}
		return;
	}

	if (fPage == kPageLanguage) {
		// the choice goes first, the others keep their order after it
		BMessage preferred, updated;
		BLocaleRoster::Default()->GetPreferredLanguages(&preferred);
		updated.AddString("language", fLanguages[id].code);
		const char* code;
		for (int32 i = 0; preferred.FindString("language", i, &code) == B_OK;
				i++) {
			if (fLanguages[id].code != code)
				updated.AddString("language", code);
		}
		roster->SetPreferredLanguages(&updated);
	} else {
		bool use24 = _Use24Hour();
		BFormattingConventions conventions(fRegions[id].code.String());
		conventions.SetExplicitUse24HourClock(use24);
		roster->SetDefaultFormattingConventions(conventions);
	}
	_Show(kPageMain);
}


//	#pragma mark - LocaleWindow


LocaleWindow::LocaleWindow()
	:
	BWindow(BScreen().Frame(), "Locale", B_NO_BORDER_WINDOW_LOOK,
		B_FLOATING_ALL_WINDOW_FEEL,
		B_NOT_MOVABLE | B_NOT_CLOSABLE | B_NOT_ZOOMABLE | B_NOT_MINIMIZABLE
			| B_NOT_RESIZABLE | B_ASYNCHRONOUS_CONTROLS,
		B_ALL_WORKSPACES)
{
	AddChild(new LocaleView(Bounds()));
}


void
LocaleWindow::MessageReceived(BMessage* message)
{
	switch (message->what) {
		case kMsgHideLocale:
			Quit();
			break;
		default:
			BWindow::MessageReceived(message);
	}
}


//	#pragma mark - DisplayView


DisplayView::DisplayView(BRect frame)
	:
	BView(frame, "display", B_FOLLOW_ALL, B_WILL_DRAW),
	fBrightness(ScreenBrightness()),
	fSliding(false)
{
	SetViewColor(B_TRANSPARENT_COLOR);
}


BRect
DisplayView::_Slider() const
{
	float unit = ShellUnit();
	float top = PageHeaderHeight() + renku::SectionHeight() + 16 * unit;
	return BRect(16 * unit, top, Bounds().right - 16 * unit,
		top + 36 * unit - 1);
}


void
DisplayView::Draw(BRect updateRect)
{
	BRect bounds = Bounds();
	SetHighColor(renku::kSurface);
	FillRect(bounds);

	float top = PageHeaderHeight();
	renku::DrawSection(this, BRect(bounds.left, top, bounds.right,
		top + renku::SectionHeight() - 1), "Brightness");
	if (fBrightness >= 0)
		renku::DrawSlider(this, _Slider(), fBrightness, renku::kIconBrightness);
	else {
		BRect caption = _Slider();
		DrawCaption(this, caption, "This screen's brightness cannot be set");
	}

	DrawPageHeader(this, "Menu", "Display");
}


void
DisplayView::MouseDown(BPoint where)
{
	SetMouseEventMask(B_POINTER_EVENTS, B_NO_POINTER_HISTORY);
	if (OnBackLine(where)) {
		Window()->PostMessage(kMsgHideDisplay);
		be_app->PostMessage(kMsgShowMenu);
		return;
	}
	fSliding = fBrightness >= 0
		&& _Slider().InsetByCopy(0, -8 * ShellUnit()).Contains(where);
	if (fSliding)
		_Slide(where);
}


void
DisplayView::MouseMoved(BPoint where, uint32 transit,
	const BMessage* dragMessage)
{
	if (fSliding)
		_Slide(where);
}


void
DisplayView::MouseUp(BPoint where)
{
	fSliding = false;
}


void
DisplayView::_Slide(BPoint where)
{
	BRect slider = _Slider();
	float level = std::min(1.0f, std::max(0.1f,
		(where.x - slider.left) / slider.Width()));
	if (fabsf(level - fBrightness) < 0.01f)
		return;
	fBrightness = level;
	SetScreenBrightness(level);
	Invalidate(slider);
}


DisplayWindow::DisplayWindow()
	:
	BWindow(BScreen().Frame(), "Display", B_NO_BORDER_WINDOW_LOOK,
		B_FLOATING_ALL_WINDOW_FEEL,
		B_NOT_MOVABLE | B_NOT_CLOSABLE | B_NOT_ZOOMABLE | B_NOT_MINIMIZABLE
			| B_NOT_RESIZABLE | B_ASYNCHRONOUS_CONTROLS,
		B_ALL_WORKSPACES)
{
	AddChild(new DisplayView(Bounds()));
}


void
DisplayWindow::MessageReceived(BMessage* message)
{
	switch (message->what) {
		case kMsgHideDisplay:
			Quit();
			break;
		default:
			BWindow::MessageReceived(message);
	}
}


//	#pragma mark - RenkuShellApp


RenkuShellApp::RenkuShellApp()
	:
	BApplication(RENKU_SHELL_SIGNATURE),
	fShell(NULL),
	fHome(NULL),
	fScreenOff(NULL)
{
}


void
RenkuShellApp::ReadyToRun()
{
	fShell = new ShellWindow();
	fShell->Show();

	if (BluetoothWanted())
		SetBluetooth(true);
	SetPointerShown(PointerShown());
	// which app is in front decides whether the top bar shows its tab
	be_roster->StartWatching(be_app_messenger,
		B_REQUEST_ACTIVATED | B_REQUEST_QUIT);
}


void
RenkuShellApp::MessageReceived(BMessage* message)
{
	switch (message->what) {
		case kMsgShowMenu:
			if (!fMenu.IsValid()) {
				MenuWindow* window = new MenuWindow(fShell);
				fMenu = BMessenger(window);
				window->Show();
			}
			break;
		case kMsgShowWifi:
			if (!fWifi.IsValid()) {
				WifiWindow* window = new WifiWindow();
				fWifi = BMessenger(window);
				window->Show();
			}
			break;
		case kMsgShowLocale:
			if (!fLocale.IsValid()) {
				LocaleWindow* window = new LocaleWindow();
				fLocale = BMessenger(window);
				window->Show();
			}
			break;
		case kMsgShowDisplay:
			if (!fDisplay.IsValid()) {
				DisplayWindow* window = new DisplayWindow();
				fDisplay = BMessenger(window);
				window->Show();
			}
			break;
		case kMsgShowBluetooth:
			if (!fBluetooth.IsValid()) {
				BluetoothWindow* window = new BluetoothWindow();
				fBluetooth = BMessenger(window);
				window->Show();
			}
			break;
		case kMsgShowShade:
			if (!fShade.IsValid() && fScreenOff == NULL) {
				// "y": a finger pulls it, the shade follows until it lifts
				ShadeWindow* window = new ShadeWindow(
					message->GetFloat("y", -1));
				fShade = BMessenger(window);
				window->Show();
			}
			break;
		case kMsgShadeDrag:
		case kMsgShadeRelease:
			fShade.SendMessage(message);
			break;
		case kMsgPowerButton:
			_PowerButton();
			break;
		case B_SOME_APP_ACTIVATED:
		case B_SOME_APP_QUIT:
		case kMsgFrontChanged:
		{
			bool shown = AppWindowShown();
			if (shown != sAppInFront) {
				sAppInFront = shown;
				if (fShell != NULL)
					fShell->PostMessage(kMsgFrontChanged);
				if (fHome != NULL)
					fHome->PostMessage(kMsgFrontChanged);
			}
			break;
		}
		case kMsgHideHome:
			if (fHome != NULL)
				fHome->PostMessage(kMsgHideHome);
			break;
		case kMsgReboot:
		case kMsgShutDown:
			BRoster::Private().ShutDown(message->what == kMsgReboot, false,
				false);
			break;
		default:
			BApplication::MessageReceived(message);
	}
}


/*!	The screen while it is "off": black over everything (on the OLED panel
	black pixels are dark), taking the touches meant for what is under it.
*/
class ScreenOffView : public BView {
public:
	ScreenOffView(BRect frame)
		:
		BView(frame, "off", B_FOLLOW_ALL, 0)
	{
		SetViewColor(0, 0, 0);
	}

	void MouseDown(BPoint where)
	{
		SetMouseEventMask(B_POINTER_EVENTS, B_NO_POINTER_HISTORY);
	}
};


/*!	The side button: the first press turns the screen off, the next turns
	it on again with the home (the launcher) over the running apps.
*/
void
RenkuShellApp::_PowerButton()
{
	if (fScreenOff == NULL) {
		fScreenOff = new BWindow(BScreen().Frame(), "Screen off",
			B_NO_BORDER_WINDOW_LOOK, kWindowScreenFeel,
			B_NOT_MOVABLE | B_NOT_CLOSABLE | B_NOT_ZOOMABLE
				| B_NOT_MINIMIZABLE | B_NOT_RESIZABLE | B_AVOID_FOCUS,
			B_ALL_WORKSPACES);
		fScreenOff->AddChild(new ScreenOffView(fScreenOff->Bounds()));
		fScreenOff->Show();
		HideCursor();
		return;
	}

	if (fHome == NULL) {
		fHome = new ShellWindow(true);
		fHome->Show();
	} else {
		fHome->Lock();
		if (fHome->IsHidden())
			fHome->Show();
		fHome->Activate();
		fHome->Unlock();
	}
	fScreenOff->Lock();
	fScreenOff->Quit();
	fScreenOff = NULL;
	ShowCursor();
}


int
main(int argc, char** argv)
{
	// Development: tools/dev.sh pushes a new build here over SSH and quits
	// the running shell; launch_daemon starts /system/RenkuMobileLauncher again and
	// that hands over to the pushed build (same team, same signature).
	static const char* kDevShell
		= "/boot/home/config/non-packaged/apps/RenkuMobileLauncher";
	if (getenv("RENKUSHELL_DEV") == NULL && access(kDevShell, X_OK) == 0) {
		setenv("RENKUSHELL_DEV", "1", 1);
		argv[0] = (char*)kDevShell;
		execv(kDevShell, argv);
		// not runnable: carry on with this one
	}

	RenkuShellApp app;
	app.Run();
	return 0;
}
