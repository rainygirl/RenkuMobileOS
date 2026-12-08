/*
 * RenkuMobileOS: system touch gestures, an input_server filter.
 *
 * A finger that lands on the status bar (the top 40 points) is held back
 * from the app under it: a pull downward asks RenkuShell for the quick
 * settings shade, which then follows the finger (its moves and its lift go
 * to RenkuShell, the lift with the speed, as a flick decides); a finger that lifts without pulling was a tap, and its
 * press and release go on to the app then (a yellow tab can sit beside the
 * notch). The touch screen presses the primary button where a finger lands
 * (apple_touch), so a mouse down is a finger down.
 * Distributed under the terms of the MIT License.
 */


#include <InputServerFilter.h>
#include <List.h>
#include <Message.h>
#include <Messenger.h>
#include <Screen.h>

#include <algorithm>
#include <new>
#include <math.h>


static const char* kShellSignature = "application/x-vnd.RenkuMobile-Shell";
static const uint32 kMsgShowShade = 'rmQS';
static const uint32 kMsgShadeDrag = 'rmQD';
static const uint32 kMsgShadeRelease = 'rmQU';

static const float kStatusBar = 40;		// points
static const float kPull = 12;			// points down that start the shade


class RenkuGestures : public BInputServerFilter {
public:
							RenkuGestures();

	virtual	filter_result	Filter(BMessage* message, BList* outList);

private:
			float			_Unit();
			void			_Track(float y);

			void			_Send(BMessage* message);

			bool			fTracking;
			float			fUnit;		// of this touch
			BMessenger		fShell;
			bool			fSent;
			float			fStartY;
			float			fLastY;
			bigtime_t		fLastWhen;
			float			fVelocity;	// pixels per second, down
			BMessage		fDown;		// the press held back
};


RenkuGestures::RenkuGestures()
	:
	fTracking(false),
	fUnit(1),
	fSent(false),
	fStartY(0),
	fLastY(0),
	fLastWhen(0),
	fVelocity(0)
{
}


/*!	One point in pixels, as RenkuMobileUI.h's Unit(). */
float
RenkuGestures::_Unit()
{
	BRect frame = BScreen().Frame();
	float unit = std::min((frame.Width() + 1) / 375.0f,
		(frame.Height() + 1) / 667.0f);
	return std::max(1.0f, floorf(unit * 4 + 0.5f) / 4);
}


/*!	To RenkuShell: its messenger is looked up once (a lookup asks the
	registrar, too slow for every move of a finger), again if it went away.
*/
void
RenkuGestures::_Send(BMessage* message)
{
	if (!fShell.IsValid())
		fShell = BMessenger(kShellSignature);
	fShell.SendMessage(message);
}


/*!	The finger's speed, smoothed over the last moves. */
void
RenkuGestures::_Track(float y)
{
	bigtime_t now = system_time();
	bigtime_t elapsed = now - fLastWhen;
	if (elapsed < 4000 && y == fLastY)
		return;
	if (elapsed > 0) {
		float velocity = (y - fLastY) * 1000000.0f / elapsed;
		// an old move counts for little; a pause stops the flick
		float weight = elapsed > 100000 ? 1.0f : 0.6f;
		fVelocity = fVelocity * (1 - weight) + velocity * weight;
	}
	fLastY = y;
	fLastWhen = now;
}


filter_result
RenkuGestures::Filter(BMessage* message, BList* outList)
{
	BPoint where;
	switch (message->what) {
		case B_MOUSE_DOWN:
			// another press from the finger that is pulling: it stays ours
			if (fTracking)
				return B_SKIP_MESSAGE;
			if (message->FindPoint("where", &where) != B_OK
				|| where.y >= kStatusBar * _Unit())
				return B_DISPATCH_MESSAGE;
			fTracking = true;
			fUnit = _Unit();
			fSent = false;
			fStartY = where.y;
			fLastY = where.y;
			fLastWhen = system_time();
			fVelocity = 0;
			fDown = *message;
			return B_SKIP_MESSAGE;

		case B_MOUSE_MOVED:
			if (!fTracking)
				return B_DISPATCH_MESSAGE;
			if (message->FindPoint("where", &where) != B_OK)
				return B_SKIP_MESSAGE;
			_Track(where.y);
			if (!fSent && where.y - fStartY >= kPull * fUnit) {
				BMessage show(kMsgShowShade);
				show.AddFloat("y", where.y);
				_Send(&show);
				fSent = true;
			} else if (fSent) {
				BMessage drag(kMsgShadeDrag);
				drag.AddFloat("y", where.y);
				_Send(&drag);
			}
			return B_SKIP_MESSAGE;

		case B_MOUSE_UP:
			if (!fTracking)
				return B_DISPATCH_MESSAGE;
			fTracking = false;
			if (fSent) {
				if (message->FindPoint("where", &where) != B_OK)
					where.y = fLastY;
				_Track(where.y);
				BMessage release(kMsgShadeRelease);
				release.AddFloat("y", where.y);
				release.AddFloat("velocity", fVelocity);
				_Send(&release);
				return B_SKIP_MESSAGE;
			}
			// no pull: a tap, for the app after all
			outList->AddItem(new BMessage(fDown));
			outList->AddItem(new BMessage(*message));
			return B_DISPATCH_MESSAGE;
	}
	return B_DISPATCH_MESSAGE;
}


extern "C" BInputServerFilter*
instantiate_input_filter()
{
	return new(std::nothrow) RenkuGestures();
}
