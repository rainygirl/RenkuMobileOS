/*
 * RenkuMobileOS: on-screen keyboard.
 *
 * An input_server device: a keyboard window at the bottom of the screen
 * whose keys are sent to the focused window as key presses, like those of a
 * hardware keyboard. It is shown while one of the applications in
 * kKeyboardApps is active (the Terminal for now); its window never takes
 * the focus, so a tap on a key leaves it with the application.
 *
 * Layout: Esc, Tab, Ctrl (applies to the next key) and the arrows; then
 * digits and three letter rows; then shift, symbols, space, delete, return.
 */


#include <Application.h>
#include <InputServerDevice.h>
#include <InterfaceDefs.h>
#include <Messenger.h>
#include <Roster.h>
#include <Screen.h>
#include <View.h>
#include <Window.h>

#include <algorithm>
#include <new>
#include <string.h>


static const char* kKeyboardApps[] = {
	"application/x-vnd.Haiku-Terminal",
	NULL
};

// BeOS greys, flat Metro keys (as in the RenkuMobileOS shell)
static const rgb_color kBackground = {152, 152, 152, 255};
static const rgb_color kKeyColor = {232, 232, 232, 255};
static const rgb_color kKeySpecialColor = {192, 192, 192, 255};
static const rgb_color kKeyActiveColor = {255, 203, 0, 255};
static const rgb_color kTextColor = {0, 0, 0, 255};
static const rgb_color kTextOnActive = {0, 0, 0, 255};

static const char* kKeyRows[3][4] = {
	{ "1234567890", "qwertyuiop", "asdfghjkl", "zxcvbnm" },
	{ "1234567890", "QWERTYUIOP", "ASDFGHJKL", "ZXCVBNM" },
	{ "1234567890", "-/:;()$&@\"", ".,?!'#%^*+", "=_\\|~<>[]" },
};

// the top row
enum {
	TOP_ESCAPE,
	TOP_TAB,
	TOP_CONTROL,
	TOP_LEFT,
	TOP_DOWN,
	TOP_UP,
	TOP_RIGHT,
	TOP_COUNT
};
static const char* kTopLabels[TOP_COUNT]
	= { "esc", "tab", "ctrl", "\xe2\x86\x90", "\xe2\x86\x93", "\xe2\x86\x91",
		"\xe2\x86\x92" };

// the bottom row
enum {
	BOTTOM_SHIFT,
	BOTTOM_SYMBOLS,
	BOTTOM_SPACE,
	BOTTOM_DELETE,
	BOTTOM_RETURN,
	BOTTOM_COUNT
};
static const float kBottomWidths[BOTTOM_COUNT]
	= { 0.15f, 0.15f, 0.36f, 0.15f, 0.19f };

// key codes of a PC keyboard, for applications that look at them
enum {
	KEY_ESCAPE		= 0x01,
	KEY_BACKSPACE	= 0x1e,
	KEY_TAB			= 0x26,
	KEY_RETURN		= 0x47,
	KEY_SPACE		= 0x5e,
	KEY_UP			= 0x57,
	KEY_LEFT		= 0x61,
	KEY_DOWN		= 0x62,
	KEY_RIGHT		= 0x63,
};

static const uint32 kMsgCheckActive = 'rkCA';
static const bigtime_t kCheckInterval = 300000;


/*!	Same unit as the RenkuMobileOS shell: points of a 375 x 667 screen. */
static float
screen_unit()
{
	BRect frame = BScreen().Frame();
	float unit = std::min((frame.Width() + 1) / 375.0f,
		(frame.Height() + 1) / 667.0f);
	return std::max(1.0f, floorf(unit * 4 + 0.5f) / 4);
}


static float
top_bar_height()
{
	// the status bar: 44pt, the notch fits in it
	return floorf(44 * screen_unit());
}


class RenkuKeyboardDevice;


class KeyboardView : public BView {
public:
							KeyboardView(BRect frame,
								RenkuKeyboardDevice* device);

	virtual	void			Draw(BRect updateRect);
	virtual	void			MouseDown(BPoint where);

	static	float			PreferredHeight();

private:
			float			_RowTop(int32 row) const;
			BRect			_CharKey(int32 row, int32 index, int32 count) const;
			BRect			_TopKey(int32 index) const;
			BRect			_BottomKey(int32 index) const;
			void			_DrawKey(BRect frame, const char* label,
								rgb_color color, rgb_color textColor);
			void			_Character(char c);
			void			_Special(const char* bytes, int32 key);

			RenkuKeyboardDevice* fDevice;
			int32			fLayer;		// 0 lower, 1 upper, 2 symbols
			bool			fControl;
			float			fUnit;
};


class KeyboardWindow : public BWindow {
public:
							KeyboardWindow(RenkuKeyboardDevice* device);

	virtual	void			MessageReceived(BMessage* message);

private:
			void			_CheckActive();
			void			_FitApplication(team_id team);

			bool			fShown;
			team_id			fFittedTeam;
};


class RenkuKeyboardDevice : public BInputServerDevice {
public:
							RenkuKeyboardDevice();

	virtual	status_t		InitCheck();
	virtual	status_t		Start(const char* name, void* cookie);
	virtual	status_t		Stop(const char* name, void* cookie);
	virtual	status_t		Control(const char* name, void* cookie,
								uint32 command, BMessage* message);

			void			SendKey(const char* bytes, int32 key,
								int32 rawChar, uint32 modifiers);

private:
			KeyboardWindow*	fWindow;
};


//	#pragma mark - KeyboardView


KeyboardView::KeyboardView(BRect frame, RenkuKeyboardDevice* device)
	:
	BView(frame, "renku keyboard", B_FOLLOW_ALL, B_WILL_DRAW),
	fDevice(device),
	fLayer(0),
	fControl(false),
	fUnit(screen_unit())
{
	SetViewColor(kBackground);
}


float
KeyboardView::PreferredHeight()
{
	float unit = screen_unit();
	return 6 * (44 * unit + 8 * unit) + 8 * unit;
}


float
KeyboardView::_RowTop(int32 row) const
{
	return 8 * fUnit + row * (44 * fUnit + 8 * fUnit);
}


BRect
KeyboardView::_CharKey(int32 row, int32 index, int32 count) const
{
	float gap = 6 * fUnit;
	float keyWidth = (Bounds().Width() - gap) / 10 - gap;
	float rowWidth = count * (keyWidth + gap) - gap;
	float left = (Bounds().Width() - rowWidth) / 2 + index * (keyWidth + gap);
	float top = _RowTop(row + 1);
	return BRect(left, top, left + keyWidth, top + 44 * fUnit);
}


BRect
KeyboardView::_TopKey(int32 index) const
{
	float gap = 6 * fUnit;
	float keyWidth = (Bounds().Width() - gap) / TOP_COUNT - gap;
	float left = gap + index * (keyWidth + gap);
	float top = _RowTop(0);
	return BRect(left, top, left + keyWidth, top + 44 * fUnit);
}


BRect
KeyboardView::_BottomKey(int32 index) const
{
	float gap = 6 * fUnit;
	float total = Bounds().Width() - 2 * gap;
	float left = gap;
	for (int32 i = 0; i < index; i++)
		left += total * kBottomWidths[i];
	float top = _RowTop(5);
	return BRect(left, top, left + total * kBottomWidths[index] - gap,
		top + 44 * fUnit);
}


void
KeyboardView::_DrawKey(BRect frame, const char* label, rgb_color color,
	rgb_color textColor)
{
	SetHighColor(color);
	FillRect(frame);
	SetHighColor(textColor);
	font_height height;
	GetFontHeight(&height);
	DrawString(label, BPoint(
		frame.left + (frame.Width() - StringWidth(label)) / 2,
		frame.top + (frame.Height() - height.ascent - height.descent) / 2
			+ height.ascent));
}


void
KeyboardView::Draw(BRect updateRect)
{
	BFont font(be_plain_font);
	font.SetSize(20 * fUnit);
	SetFont(&font);
	for (int32 row = 0; row < 4; row++) {
		const char* keys = kKeyRows[fLayer][row];
		int32 count = strlen(keys);
		for (int32 i = 0; i < count; i++) {
			char label[2] = { keys[i], 0 };
			_DrawKey(_CharKey(row, i, count), label, kKeyColor, kTextColor);
		}
	}

	font = be_bold_font;
	font.SetSize(15 * fUnit);
	SetFont(&font);
	for (int32 i = 0; i < TOP_COUNT; i++) {
		bool active = i == TOP_CONTROL && fControl;
		_DrawKey(_TopKey(i), kTopLabels[i],
			active ? kKeyActiveColor : kKeySpecialColor,
			active ? kTextOnActive : kTextColor);
	}

	const char* labels[BOTTOM_COUNT] = { fLayer == 1 ? "SHIFT" : "shift",
		fLayer == 2 ? "abc" : "#+=", "space", "del", "return" };
	for (int32 i = 0; i < BOTTOM_COUNT; i++) {
		bool accent = i == BOTTOM_RETURN;
		_DrawKey(_BottomKey(i), labels[i],
			accent ? kKeyActiveColor : kKeySpecialColor,
			accent ? kTextOnActive : kTextColor);
	}
}


void
KeyboardView::_Character(char c)
{
	char bytes[2] = { c, 0 };
	uint32 modifiers = 0;
	if (fControl) {
		if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '['
			|| c == '\\' || c == ']' || c == '^' || c == '_' || c == '@') {
			bytes[0] = c & 0x1f;
		}
		modifiers = B_CONTROL_KEY | B_LEFT_CONTROL_KEY;
		fControl = false;
		Invalidate();
	} else if (c >= 'A' && c <= 'Z')
		modifiers = B_SHIFT_KEY | B_LEFT_SHIFT_KEY;

	fDevice->SendKey(bytes, c == ' ' ? KEY_SPACE : 0, c, modifiers);
}


void
KeyboardView::_Special(const char* bytes, int32 key)
{
	uint32 modifiers = 0;
	if (fControl) {
		modifiers = B_CONTROL_KEY | B_LEFT_CONTROL_KEY;
		fControl = false;
		Invalidate();
	}
	fDevice->SendKey(bytes, key, bytes[0], modifiers);
}


void
KeyboardView::MouseDown(BPoint where)
{
	float slackX = 3 * fUnit;
	float slackY = 4 * fUnit;

	for (int32 row = 0; row < 4; row++) {
		const char* keys = kKeyRows[fLayer][row];
		int32 count = strlen(keys);
		for (int32 i = 0; i < count; i++) {
			if (!_CharKey(row, i, count).InsetByCopy(-slackX, -slackY)
					.Contains(where)) {
				continue;
			}
			_Character(keys[i]);
			if (fLayer == 1) {
				fLayer = 0;
				Invalidate();
			}
			return;
		}
	}

	for (int32 i = 0; i < TOP_COUNT; i++) {
		if (!_TopKey(i).InsetByCopy(-slackX, -slackY).Contains(where))
			continue;
		switch (i) {
			case TOP_ESCAPE:
				_Special("\x1b", KEY_ESCAPE);
				break;
			case TOP_TAB:
				_Special("\t", KEY_TAB);
				break;
			case TOP_CONTROL:
				fControl = !fControl;
				Invalidate();
				break;
			case TOP_LEFT:
			{
				const char bytes[2] = { B_LEFT_ARROW, 0 };
				_Special(bytes, KEY_LEFT);
				break;
			}
			case TOP_DOWN:
			{
				const char bytes[2] = { B_DOWN_ARROW, 0 };
				_Special(bytes, KEY_DOWN);
				break;
			}
			case TOP_UP:
			{
				const char bytes[2] = { B_UP_ARROW, 0 };
				_Special(bytes, KEY_UP);
				break;
			}
			case TOP_RIGHT:
			{
				const char bytes[2] = { B_RIGHT_ARROW, 0 };
				_Special(bytes, KEY_RIGHT);
				break;
			}
		}
		return;
	}

	for (int32 i = 0; i < BOTTOM_COUNT; i++) {
		if (!_BottomKey(i).InsetByCopy(-slackX, -slackY).Contains(where))
			continue;
		switch (i) {
			case BOTTOM_SHIFT:
				fLayer = fLayer == 1 ? 0 : 1;
				Invalidate();
				break;
			case BOTTOM_SYMBOLS:
				fLayer = fLayer == 2 ? 0 : 2;
				Invalidate();
				break;
			case BOTTOM_SPACE:
				_Character(' ');
				break;
			case BOTTOM_DELETE:
			{
				const char bytes[2] = { B_BACKSPACE, 0 };
				_Special(bytes, KEY_BACKSPACE);
				break;
			}
			case BOTTOM_RETURN:
			{
				const char bytes[2] = { B_ENTER, 0 };
				_Special(bytes, KEY_RETURN);
				break;
			}
		}
		return;
	}
}


//	#pragma mark - KeyboardWindow


KeyboardWindow::KeyboardWindow(RenkuKeyboardDevice* device)
	:
	BWindow(BRect(0, 0, 0, 0), "Keyboard", B_NO_BORDER_WINDOW_LOOK,
		B_FLOATING_ALL_WINDOW_FEEL,
		B_AVOID_FOCUS | B_WILL_ACCEPT_FIRST_CLICK | B_NOT_MOVABLE
			| B_NOT_RESIZABLE | B_NOT_CLOSABLE | B_NOT_ZOOMABLE
			| B_NOT_MINIMIZABLE,
		B_ALL_WORKSPACES),
	fShown(false),
	fFittedTeam(-1)
{
	BRect screen = BScreen().Frame();
	float height = KeyboardView::PreferredHeight();
	MoveTo(0, screen.bottom - height + 1);
	ResizeTo(screen.Width(), height - 1);
	AddChild(new KeyboardView(Bounds(), device));
}


/*!	Shows the keyboard while an application from kKeyboardApps is active. */
void
KeyboardWindow::_CheckActive()
{
	app_info info;
	bool wanted = false;
	if (be_roster->GetActiveAppInfo(&info) == B_OK) {
		for (int32 i = 0; kKeyboardApps[i] != NULL; i++) {
			if (strcasecmp(info.signature, kKeyboardApps[i]) == 0)
				wanted = true;
		}
	}

	if (wanted && !fShown) {
		Show();
		fShown = true;
	} else if (!wanted && fShown) {
		Hide();
		fShown = false;
	}

	if (wanted && info.team != fFittedTeam) {
		_FitApplication(info.team);
		fFittedTeam = info.team;
	} else if (!wanted)
		fFittedTeam = -1;
}


/*!	Moves the application's front window into the space between the shell's
	top bar and the keyboard (by scripting: every BWindow has a "Frame").
*/
void
KeyboardWindow::_FitApplication(team_id team)
{
	BMessenger application(NULL, team);
	if (!application.IsValid())
		return;

	// leave room for the window's tab above its frame
	float unit = screen_unit();
	BRect frame = BScreen().Frame();
	frame.top = top_bar_height() + 22 * unit;
	frame.bottom = Frame().top - 4 * unit;
	frame.left += 2 * unit;
	frame.right -= 2 * unit;

	BMessage setFrame(B_SET_PROPERTY);
	setFrame.AddSpecifier("Frame");
	setFrame.AddSpecifier("Window", (int32)0);
	setFrame.AddRect("data", frame);
	BMessage reply;
	application.SendMessage(&setFrame, &reply, 500000, 500000);
}


void
KeyboardWindow::MessageReceived(BMessage* message)
{
	if (message->what == kMsgCheckActive) {
		_CheckActive();
		return;
	}
	BWindow::MessageReceived(message);
}


//	#pragma mark - RenkuKeyboardDevice


RenkuKeyboardDevice::RenkuKeyboardDevice()
	:
	fWindow(NULL)
{
}


status_t
RenkuKeyboardDevice::InitCheck()
{
	static input_device_ref keyboard
		= { (char*)"Renku Keyboard", B_KEYBOARD_DEVICE, (void*)this };
	static input_device_ref* devices[2] = { &keyboard, NULL };
	RegisterDevices(devices);
	return B_OK;
}


static status_t
check_thread(void* data)
{
	BMessenger* messenger = (BMessenger*)data;
	while (messenger->SendMessage(kMsgCheckActive) == B_OK)
		snooze(kCheckInterval);
	delete messenger;
	return B_OK;
}


status_t
RenkuKeyboardDevice::Start(const char* name, void* cookie)
{
	if (fWindow != NULL)
		return B_OK;
	fWindow = new(std::nothrow) KeyboardWindow(this);
	if (fWindow == NULL)
		return B_NO_MEMORY;
	// start the window's looper, hidden until a keyboard application is
	// active
	fWindow->Hide();
	fWindow->Show();

	// poll for the active application; ends once the window is gone
	BMessenger* messenger = new(std::nothrow) BMessenger(fWindow);
	thread_id thread = messenger != NULL
		? spawn_thread(check_thread, "renku keyboard check",
			B_LOW_PRIORITY, messenger) : -1;
	if (thread >= 0)
		resume_thread(thread);
	else
		delete messenger;
	return B_OK;
}


status_t
RenkuKeyboardDevice::Stop(const char* name, void* cookie)
{
	if (fWindow != NULL && fWindow->Lock()) {
		fWindow->Quit();
		fWindow = NULL;
	}
	return B_OK;
}


status_t
RenkuKeyboardDevice::Control(const char* name, void* cookie, uint32 command,
	BMessage* message)
{
	return B_OK;
}


void
RenkuKeyboardDevice::SendKey(const char* bytes, int32 key, int32 rawChar,
	uint32 modifiers)
{
	for (int32 i = 0; i < 2; i++) {
		BMessage* message = new(std::nothrow) BMessage(
			i == 0 ? B_KEY_DOWN : B_KEY_UP);
		if (message == NULL)
			return;
		message->AddInt64("when", system_time());
		message->AddInt32("key", key);
		message->AddInt32("modifiers", modifiers);
		message->AddInt32("raw_char", rawChar);
		for (int32 j = 0; bytes[j] != '\0'; j++)
			message->AddInt8("byte", bytes[j]);
		message->AddString("bytes", bytes);
		if (EnqueueMessage(message) != B_OK)
			delete message;
	}
}


extern "C" BInputServerDevice*
instantiate_input_device()
{
	return new(std::nothrow) RenkuKeyboardDevice();
}
