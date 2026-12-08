/*
 * Renku Mobile design system, drawn with the Interface Kit: the colours,
 * the yellow tab header, flat grouped lists, line icons, switches, bevelled
 * buttons and bottom sheets. Header only, so applications can carry a copy.
 *
 * Sizes are in points: multiply by Unit() (an iPhone X is 3 px per point).
 * Distributed under the terms of the MIT License.
 */
#ifndef RENKU_MOBILE_UI_H
#define RENKU_MOBILE_UI_H


#include <Bitmap.h>
#include <Font.h>
#include <GradientLinear.h>
#include <Point.h>
#include <Rect.h>
#include <Screen.h>
#include <String.h>
#include <View.h>

#include <algorithm>
#include <math.h>
#include <time.h>


namespace renku {


// colour tokens: the key colours are the same in both themes
static const rgb_color kYellow = {255, 203, 0, 255};		// be-yellow
static const rgb_color kOnYellow = {0, 0, 0, 255};
static const rgb_color kBlue = {51, 102, 152, 255};			// be-blue
static const rgb_color kOnBlue = {255, 255, 255, 255};
static const rgb_color kNavy = {0, 51, 102, 255};			// be-navy
static const rgb_color kRed = {204, 51, 51, 255};
static const rgb_color kGreen = {47, 125, 50, 255};
static const rgb_color kBar = {0, 0, 0, 255};

#ifdef RENKU_MOBILE_LIGHT
// "panel" theme: the BeOS panel grey
static const rgb_color kBlueText = {31, 77, 122, 255};
static const rgb_color kRedText = {163, 32, 32, 255};
static const rgb_color kSurface = {216, 216, 216, 255};
static const rgb_color kRaised = {232, 232, 232, 255};
static const rgb_color kSunken = {196, 196, 196, 255};
static const rgb_color kField = {255, 255, 255, 255};
static const rgb_color kInk = {0, 0, 0, 255};
static const rgb_color kMuted = {88, 88, 88, 255};
static const rgb_color kLine = {152, 152, 152, 255};
static const rgb_color kBevelLight = {255, 255, 255, 255};
static const rgb_color kBevelDark = {152, 152, 152, 255};
static const rgb_color kStarOn = {178, 143, 0, 255};
#else
// "night" theme, the default
static const rgb_color kBlueText = {143, 182, 224, 255};
static const rgb_color kRedText = {255, 138, 128, 255};
static const rgb_color kSurface = {30, 30, 30, 255};
static const rgb_color kRaised = {44, 44, 44, 255};
static const rgb_color kSunken = {20, 20, 20, 255};
static const rgb_color kField = {20, 20, 20, 255};
static const rgb_color kInk = {242, 242, 242, 255};
static const rgb_color kMuted = {166, 166, 166, 255};
static const rgb_color kLine = {74, 74, 74, 255};
static const rgb_color kBevelLight = {60, 60, 60, 255};
static const rgb_color kBevelDark = {10, 10, 10, 255};
static const rgb_color kStarOn = {255, 203, 0, 255};
#endif
static const rgb_color kWhite = {255, 255, 255, 255};
static const rgb_color kGrey = {88, 88, 88, 255};


/*!	One point in pixels: the screen against a 375 x 667 point phone, in
	quarter steps.
*/
static inline float
Unit()
{
	BRect frame = BScreen().Frame();
	float unit = std::min((frame.Width() + 1) / 375.0f,
		(frame.Height() + 1) / 667.0f);
	return std::max(1.0f, floorf(unit * 4 + 0.5f) / 4);
}


/*!	Height of the notch on tall (19.5:9) screens, in pixels. */
static inline float
SafeTop()
{
	BRect frame = BScreen().Frame();
	if ((frame.Height() + 1) / (frame.Width() + 1) < 2.0f)
		return 0;
	return floorf(30 * Unit());
}


/*!	The status bar: 44 points under the notch. */
static inline float
StatusBarHeight()
{
	// 44pt, as iOS: the notch (30pt) fits in it, the clock beside it
	return floorf(44 * Unit());
}


/*!	Room for the home indicator at the bottom of tall screens. */
static inline float
SafeBottom()
{
	return SafeTop() > 0 ? floorf(24 * Unit()) : 0;
}


static inline float
Ascent(BView* view)
{
	font_height height;
	view->GetFontHeight(&height);
	return ceilf(height.ascent);
}


static inline float
LineHeight(BView* view)
{
	font_height height;
	view->GetFontHeight(&height);
	return ceilf(height.ascent + height.descent);
}


enum {
	kWeightPlain = 0,
	kWeightBold,
	kWeightLight
};


/*!	The BeOS faces: plain and bold (Swiss 721 there, Noto Sans here). */
static inline void
SetFont(BView* view, float points, int weight = kWeightPlain)
{
	BFont font(weight == kWeightBold ? be_bold_font : be_plain_font);
	if (weight == kWeightLight) {
		font_family family;
		font_style style;
		font.GetFamilyAndStyle(&family, &style);
		font.SetFamilyAndStyle(family, "Light");
	}
	font.SetSize(points * Unit());
	view->SetFont(&font);
}


/*!	Draws \a text in \a rect, vertically centred, truncated to fit;
	\a align: 0 left, 1 centre, 2 right.
*/
static inline void
DrawText(BView* view, const char* text, BRect rect, int align = 0)
{
	BString truncated(text);
	BFont font;
	view->GetFont(&font);
	font.TruncateString(&truncated, B_TRUNCATE_END, rect.Width());
	float width = view->StringWidth(truncated.String());
	float x = rect.left;
	if (align == 1)
		x = rect.left + (rect.Width() - width) / 2;
	else if (align == 2)
		x = rect.right - width;
	view->DrawString(truncated.String(), BPoint(x,
		floorf(rect.top + (rect.Height() - LineHeight(view)) / 2
			+ Ascent(view))));
}


/*!	The BeOS bevel: light on the top and left edge, dark on the bottom and
	right (swapped when \a pressed).
*/
static inline void
StrokeBevel(BView* view, BRect rect, bool pressed = false,
	rgb_color light = kBevelLight, rgb_color dark = kBevelDark)
{
	float unit = std::max(1.0f, floorf(Unit() / 2));
	view->SetPenSize(unit);
	view->SetHighColor(pressed ? dark : light);
	view->StrokeLine(rect.LeftBottom(), rect.LeftTop());
	view->StrokeLine(rect.LeftTop(), rect.RightTop());
	view->SetHighColor(pressed ? light : dark);
	view->StrokeLine(rect.RightTop(), rect.RightBottom());
	view->StrokeLine(rect.RightBottom(), rect.LeftBottom());
	view->SetPenSize(1);
}


static inline void
FillLine(BView* view, float y, float left, float right, rgb_color color = kLine)
{
	view->SetHighColor(color);
	view->FillRect(BRect(left, y, right, y + std::max(1.0f, floorf(Unit() / 2))
		- 1));
}


//	#pragma mark - icons


enum Icon {
	kIconNone = 0,
	kIconWifi,
	kIconBluetooth,
	kIconAirplane,
	kIconTerminal,
	kIconRestart,
	kIconPower,
	kIconSound,
	kIconInfo,
	kIconRadio,
	kIconGlobe,
	kIconStar,
	kIconStarFilled,
	kIconClock,
	kIconPlay,
	kIconPause,
	kIconStop,
	kIconSearch,
	kIconChevron,
	kIconBack,
	kIconLock,
	kIconApps,
	kIconSettings,
	kIconHeadphones,
	kIconPointer,
	kIconBrightness
};


/*!	A 24 point line icon (2 point strokes, square ends) in the high colour,
	centred on \a center, \a points tall. \a level is for kIconWifi: the
	number of lit arcs (0 to 3; 0 draws all three, struck through).
*/
static inline void
DrawIcon(BView* view, Icon icon, BPoint center, float points = 20,
	int level = 3)
{
	float s = points * Unit() / 24;		// one icon unit
	float pen = std::max(1.0f, floorf(2 * s + 0.5f));
	view->SetPenSize(pen);
	view->SetLineMode(B_SQUARE_CAP, B_MITER_JOIN);
#define P(px, py) BPoint(center.x + ((px) - 12) * s, center.y + ((py) - 12) * s)
#define R(l, t, r, b) BRect(center.x + ((l) - 12) * s, center.y + ((t) - 12) * s, \
		center.x + ((r) - 12) * s, center.y + ((b) - 12) * s)
	switch (icon) {
		case kIconWifi:
		{
			// a round dot and three thick arcs with round ends fanning up
			// from it. Arcs past \a level are dimmed; level 0 dims all and
			// strikes them out.
			// proportions measured from the reference icon, fitted to the
			// 24 unit box
			BPoint apex = P(12, 18.2f);
			const float kFrom = 42, kSpan = 96;
			const int kSteps = 24, kCap = 10;
			const float kThick = 2.2f;
			const float radii[3] = { 5.4f, 9.65f, 13.7f };
			rgb_color color = view->HighColor();
			for (int i = 0; i < 4; i++) {
				bool lit = level > 0 && (i == 0 || i <= level);
				if (!lit) {
					rgb_color dim = color;
					dim.alpha = 80;
					view->SetDrawingMode(B_OP_ALPHA);
					view->SetBlendingMode(B_CONSTANT_ALPHA, B_ALPHA_OVERLAY);
					view->SetHighColor(dim);
				}
				if (i == 0)
					view->FillEllipse(apex, 2.45f * s, 2.45f * s);
				else {
					// one outline: outer arc, round end, inner arc, round end
					float mid = radii[i - 1] * s;
					float half = kThick / 2 * s;
					BPoint shape[2 * (kSteps + 1) + 2 * (kCap - 1)];
					int count = 0;
					float from = kFrom * M_PI / 180;
					float to = (kFrom + kSpan) * M_PI / 180;
					for (int k = 0; k <= kSteps; k++) {
						float a = from + (to - from) * k / kSteps;
						shape[count++] = BPoint(apex.x + cosf(a) * (mid + half),
							apex.y - sinf(a) * (mid + half));
					}
					BPoint end(apex.x + cosf(to) * mid, apex.y - sinf(to) * mid);
					for (int k = 1; k < kCap; k++) {
						float a = to + M_PI * k / kCap;
						shape[count++] = BPoint(end.x + cosf(a) * half,
							end.y - sinf(a) * half);
					}
					for (int k = kSteps; k >= 0; k--) {
						float a = from + (to - from) * k / kSteps;
						shape[count++] = BPoint(apex.x + cosf(a) * (mid - half),
							apex.y - sinf(a) * (mid - half));
					}
					BPoint start(apex.x + cosf(from) * mid,
						apex.y - sinf(from) * mid);
					for (int k = 1; k < kCap; k++) {
						float a = from + M_PI + M_PI * k / kCap;
						shape[count++] = BPoint(start.x + cosf(a) * half,
							start.y - sinf(a) * half);
					}
					view->FillPolygon(shape, count);
				}
				if (!lit) {
					view->SetHighColor(color);
					view->SetDrawingMode(B_OP_COPY);
				}
			}
			if (level <= 0)
				view->StrokeLine(P(5, 5), P(19, 19));
			break;
		}
		case kIconBluetooth:
			view->StrokeLine(P(7, 7), P(17, 16));
			view->StrokeLine(P(17, 16), P(12, 21));
			view->StrokeLine(P(12, 21), P(12, 3));
			view->StrokeLine(P(12, 3), P(17, 8));
			view->StrokeLine(P(17, 8), P(7, 17));
			break;
		case kIconAirplane:
		{
			BPoint body[] = { P(12, 2), P(13.5f, 4), P(13.5f, 9), P(21, 14),
				P(21, 16), P(13.5f, 13.5f), P(13.5f, 18), P(16, 20), P(16, 22),
				P(12, 20.5f), P(8, 22), P(8, 20), P(10.5f, 18),
				P(10.5f, 13.5f), P(3, 16), P(3, 14), P(10.5f, 9),
				P(10.5f, 4) };
			view->FillPolygon(body, 18);
			break;
		}
		case kIconTerminal:
			view->StrokeRect(R(3, 4, 21, 20));
			view->StrokeLine(P(7, 9), P(10, 12));
			view->StrokeLine(P(10, 12), P(7, 15));
			view->StrokeLine(P(12, 15), P(16, 15));
			break;
		case kIconRestart:
			view->StrokeArc(P(12, 13), 7.5f * s, 7.5f * s, 120, 300);
			view->StrokeLine(P(5, 5), P(5, 10));
			view->StrokeLine(P(5, 10), P(10, 10));
			break;
		case kIconPower:
			view->StrokeArc(P(12, 13), 8 * s, 8 * s, 120, 300);
			view->StrokeLine(P(12, 3), P(12, 12));
			break;
		case kIconSound:
		{
			BPoint cone[] = { P(4, 9), P(8, 9), P(13, 5), P(13, 19), P(8, 15),
				P(4, 15) };
			view->FillPolygon(cone, 6);
			view->StrokeArc(P(13, 12), 4 * s, 4 * s, -50, 100);
			view->StrokeArc(P(13, 12), 8 * s, 8 * s, -50, 100);
			break;
		}
		case kIconInfo:
			view->StrokeEllipse(P(12, 12), 9 * s, 9 * s);
			view->StrokeLine(P(12, 11), P(12, 17));
			view->FillRect(R(11, 6.5f, 13, 8.5f));
			break;
		case kIconRadio:
			view->StrokeRect(R(3, 8, 21, 20));
			view->StrokeLine(P(7, 8), P(17, 3));
			view->StrokeEllipse(P(15, 14), 3 * s, 3 * s);
			view->StrokeLine(P(6, 12), P(9, 12));
			view->StrokeLine(P(6, 16), P(9, 16));
			break;
		case kIconGlobe:
			view->StrokeEllipse(P(12, 12), 9 * s, 9 * s);
			view->StrokeEllipse(P(12, 12), 4 * s, 9 * s);
			view->StrokeLine(P(3, 12), P(21, 12));
			break;
		case kIconStar:
		case kIconStarFilled:
		{
			BPoint star[10];
			for (int i = 0; i < 10; i++) {
				float angle = -M_PI / 2 + i * M_PI / 5;
				float radius = (i % 2 == 0 ? 9.5f : 4.2f) * s;
				star[i] = BPoint(center.x + cosf(angle) * radius,
					center.y + 1 * s + sinf(angle) * radius);
			}
			if (icon == kIconStarFilled)
				view->FillPolygon(star, 10);
			else
				view->StrokePolygon(star, 10);
			break;
		}
		case kIconClock:
			view->StrokeEllipse(P(12, 12), 9 * s, 9 * s);
			view->StrokeLine(P(12, 7), P(12, 12));
			view->StrokeLine(P(12, 12), P(16, 14));
			break;
		case kIconPlay:
		{
			BPoint play[] = { P(7, 4), P(19, 12), P(7, 20) };
			view->FillPolygon(play, 3);
			break;
		}
		case kIconPause:
			view->FillRect(R(6, 5, 10, 19));
			view->FillRect(R(14, 5, 18, 19));
			break;
		case kIconStop:
			view->FillRect(R(6, 6, 18, 18));
			break;
		case kIconSearch:
			view->StrokeEllipse(P(10, 10), 6 * s, 6 * s);
			view->StrokeLine(P(15, 15), P(20, 20));
			break;
		case kIconChevron:
			view->StrokeLine(P(9, 5), P(16, 12));
			view->StrokeLine(P(16, 12), P(9, 19));
			break;
		case kIconBack:
			view->StrokeLine(P(15, 5), P(8, 12));
			view->StrokeLine(P(8, 12), P(15, 19));
			break;
		case kIconLock:
			view->StrokeRect(R(5, 11, 19, 20));
			view->StrokeArc(P(12, 10), 4 * s, 5 * s, 0, 180);
			view->StrokeLine(P(8, 10), P(8, 11));
			view->StrokeLine(P(16, 10), P(16, 11));
			break;
		case kIconPointer:
		{
			// the arrow pointer
			BPoint arrow[] = { P(7, 3), P(7, 19), P(11, 15), P(14, 21),
				P(16.5f, 20), P(13.5f, 14), P(19, 14) };
			view->FillPolygon(arrow, 7);
			break;
		}
		case kIconBrightness:
			// a sun: a disc and eight rays
			view->FillEllipse(P(12, 12), 4 * s, 4 * s);
			for (int i = 0; i < 8; i++) {
				float angle = i * M_PI / 4;
				view->StrokeLine(
					BPoint(center.x + cosf(angle) * 7 * s,
						center.y + sinf(angle) * 7 * s),
					BPoint(center.x + cosf(angle) * 10 * s,
						center.y + sinf(angle) * 10 * s));
			}
			break;
		case kIconApps:
			view->FillRect(R(4, 4, 10, 10));
			view->FillRect(R(14, 4, 20, 10));
			view->FillRect(R(4, 14, 10, 20));
			view->FillRect(R(14, 14, 20, 20));
			break;
		case kIconSettings:
			view->StrokeEllipse(P(12, 12), 3 * s, 3 * s);
			for (int i = 0; i < 8; i++) {
				float angle = i * M_PI / 4;
				view->StrokeLine(
					BPoint(center.x + cosf(angle) * 6.5f * s,
						center.y + sinf(angle) * 6.5f * s),
					BPoint(center.x + cosf(angle) * 9.5f * s,
						center.y + sinf(angle) * 9.5f * s));
			}
			view->StrokeEllipse(P(12, 12), 6.5f * s, 6.5f * s);
			break;
		case kIconHeadphones:
			view->StrokeArc(P(12, 13), 8 * s, 8 * s, 0, 180);
			view->FillRect(R(3, 13, 7, 20));
			view->FillRect(R(17, 13, 21, 20));
			break;
		case kIconNone:
			break;
	}
#undef P
#undef R
	view->SetPenSize(1);
	view->SetLineMode(B_BUTT_CAP, B_MITER_JOIN);
}


/*!	A 32 point square in a BeOS colour with a white icon: the leading icon
	of a menu row.
*/
static inline void
DrawIconChip(BView* view, BRect rect, rgb_color color, Icon icon,
	rgb_color ink = kWhite, int level = 3)
{
	view->SetHighColor(color);
	view->FillRect(rect);
	StrokeBevel(view, rect, false, tint_color(color, B_LIGHTEN_1_TINT),
		tint_color(color, B_DARKEN_2_TINT));
	view->SetHighColor(ink);
	DrawIcon(view, icon, BPoint(rect.left + rect.Width() / 2,
		rect.top + rect.Height() / 2), 20, level);
}


//	#pragma mark - status bar and header


/*!	The status bar, black with white text: the clock, and \a wifiBars and
	\a bluetooth as icons, all in the right ear of the notch. \a playing
	puts the yellow "something runs" square on the left.
*/
static inline void
DrawStatusBar(BView* view, BRect frame, int wifiBars, bool bluetooth,
	bool playing = false)
{
	float unit = Unit();
	view->SetHighColor(kBar);
	view->FillRect(frame);

	time_t now = time(NULL);
	struct tm local;
	localtime_r(&now, &local);
	char clock[16];
	strftime(clock, sizeof(clock), "%H:%M", &local);

	// the right ear (or the whole bar without a notch)
	BRect band(frame.left, frame.top, frame.right, frame.top + 44 * unit);
	float x = band.right - 16 * unit;
	view->SetHighColor(kWhite);
	SetFont(view, 15, kWeightBold);
	float width = view->StringWidth(clock);
	view->DrawString(clock, BPoint(x - width, floorf(band.top
		+ (band.Height() - LineHeight(view)) / 2 + Ascent(view))));
	x -= width + 8 * unit;
	float cy = band.top + band.Height() / 2;
	if (bluetooth) {
		DrawIcon(view, kIconBluetooth, BPoint(x - 8 * unit, cy), 17);
		x -= 20 * unit;
	}
	DrawIcon(view, kIconWifi, BPoint(x - 8 * unit, cy + unit), 15, wifiBars);

	if (playing) {
		// a play triangle, pointing right
		float size = 10 * unit;
		float left = frame.left + 24 * unit;
		view->SetHighColor(kYellow);
		view->FillTriangle(BPoint(left, cy - size / 2),
			BPoint(left + size * 0.87f, cy), BPoint(left, cy + size / 2));
	}
}


/*!	The height of the yellow tab: the BeOS window tab as app_server's
	default decorator draws it on this screen.
*/
static inline float
TabHeight()
{
	return floorf(28 * Unit());
}


/*!	Height of the header: status bar, the yellow tab row, and the large
	title when there is one.
*/
static inline float
HeaderHeight(bool largeTitle)
{
	float unit = Unit();
	return StatusBarHeight() + floorf(8 * unit) + TabHeight()
		+ (largeTitle ? floorf(52 * unit) : 0);
}


/*!	The width of the notch's left ear on a notched phone (the iPhone X
	sensor housing is 209pt wide), or 0.
*/
static inline float
EarWidth()
{
	if (SafeTop() <= 0)
		return 0;
	return floorf((BScreen().Frame().Width() + 1 - 209 * Unit()) / 2);
}


/*!	Where the yellow tab holding \a label goes, the same on every screen:
	16pt from the left, in the left ear beside the notch when it fits
	there, else in the row under the status bar.
*/
static inline BRect
YellowTabFrame(const char* label, bool back)
{
	float unit = Unit();
	BFont font(be_bold_font);
	font.SetSize(14 * unit);
	float width = floorf((back ? 32 : 14) * unit + font.StringWidth(label)
		+ 14 * unit);
	float left = floorf(16 * unit);
	float height = TabHeight();
	float ear = EarWidth();
	float top;
	if (ear > 0 && left + width <= ear - 4 * unit)
		top = floorf(22 * unit - height / 2);	// centred as the clock is
	else
		top = StatusBarHeight() + floorf(8 * unit);
	return BRect(left, top, left + width, top + height - 1);
}


/*!	Whether the tab for \a label sits beside the notch. */
static inline bool
YellowTabInEar(const char* label, bool back)
{
	return YellowTabFrame(label, back).bottom < StatusBarHeight();
}


/*!	The yellow tab, drawn as app_server's default decorator draws a window
	tab, so the mobile screens and the windows of desktop apps wear the same
	title: square corners, a darker frame (light on the left and top, dark on
	the right), the bevel inside it, a fill fading from pale to be-yellow
	down the tab, and a bold title; 28pt tall, a little larger than a
	window's, as a phone's title. No close or zoom box: a back chevron
	before the title when \a back. Its bottom edge on \a bottom; returns
	its frame.
*/
static inline BRect
DrawYellowTab(BView* view, float left, float bottom, const char* label,
	bool back)
{
	float unit = Unit();
	float pen = std::max(1.0f, floorf(unit / 2));
	float height = TabHeight();
	SetFont(view, 14, kWeightBold);
	float textWidth = view->StringWidth(label);
	float textLeft = back ? floorf(32 * unit) : floorf(14 * unit);
	BRect tab(left, bottom - height + 1,
		floorf(left + textLeft + textWidth + 14 * unit), bottom);

	rgb_color light = tint_color(kYellow,
		(B_LIGHTEN_MAX_TINT + B_LIGHTEN_2_TINT) / 2);
	rgb_color bevel = tint_color(kYellow, B_LIGHTEN_2_TINT);
	rgb_color shadow = tint_color(kYellow, (B_DARKEN_1_TINT + B_NO_TINT) / 2);
	rgb_color frameLight = tint_color(kYellow, B_DARKEN_2_TINT);
	rgb_color frameDark = tint_color(kYellow, B_DARKEN_3_TINT);

	// the fill, pale at the top
	BGradientLinear fill(BPoint(tab.left, tab.top), BPoint(tab.left,
		tab.bottom));
	fill.AddColor(light, 0);
	fill.AddColor(kYellow, 255);
	view->FillRect(tab, fill);

	// the frame, then the bevel and the shadow inside it
	view->SetPenSize(pen);
	view->SetHighColor(frameLight);
	view->StrokeLine(BPoint(tab.left, tab.bottom), tab.LeftTop());
	view->StrokeLine(tab.LeftTop(), tab.RightTop());
	view->SetHighColor(frameDark);
	view->StrokeLine(tab.RightTop(), tab.RightBottom());
	view->SetHighColor(bevel);
	view->StrokeLine(BPoint(tab.left + pen, tab.bottom),
		BPoint(tab.left + pen, tab.top + pen));
	view->StrokeLine(BPoint(tab.left + pen, tab.top + pen),
		BPoint(tab.right - pen, tab.top + pen));
	view->SetHighColor(shadow);
	view->StrokeLine(BPoint(tab.right - pen, tab.top + 2 * pen),
		BPoint(tab.right - pen, tab.bottom));

	view->SetPenSize(1);

	view->SetHighColor(kOnYellow);
	if (back) {
		DrawIcon(view, kIconBack, BPoint(tab.left + 18 * unit,
			tab.top + (tab.Height() + pen) / 2), 16);
	}
	SetFont(view, 14, kWeightBold);
	view->DrawString(label, BPoint(tab.left + textLeft, floorf(tab.top
		+ (tab.Height() + 2 * pen - LineHeight(view)) / 2 + Ascent(view))));
	return tab;
}


struct Header {
	const char*	tab;		// the yellow tab's label
	bool		back;		// a chevron in the tab: tapping it goes back
	const char*	title;		// large title, or NULL
	const char*	action;		// text button at the right, or NULL
	Icon		actionIcon;	// an icon button there instead (kIconNone: none)
	int			wifiBars;
	bool		bluetooth;
	bool		playing;

	Header()
		:
		tab(""), back(false), title(NULL), action(NULL),
		actionIcon(kIconNone), wifiBars(3),
		bluetooth(false), playing(false)
	{
	}
};


/*!	Draws the whole header across the top of \a view: status bar, the row
	with the yellow tab and the hairline under it, the large title. Returns
	the tab's frame (the back button), in \a actionFrame the action's.
*/
static inline BRect
DrawHeader(BView* view, const Header& header, BRect* actionFrame = NULL)
{
	float unit = Unit();
	BRect bounds = view->Bounds();
	float height = HeaderHeight(header.title != NULL);
	view->SetHighColor(kSurface);
	view->FillRect(BRect(bounds.left, bounds.top, bounds.right,
		bounds.top + height - 1));

	DrawStatusBar(view, BRect(bounds.left, bounds.top, bounds.right,
		bounds.top + StatusBarHeight() - 1), header.wifiBars,
		header.bluetooth, header.playing);

	// the row under the status bar: the tab (unless it fits beside the
	// notch) and the action
	float rowTop = bounds.top + StatusBarHeight() + floorf(8 * unit);
	float tabBottom = rowTop + TabHeight() - 1;
	FillLine(view, tabBottom, bounds.left, bounds.right);
	BRect frame = YellowTabFrame(header.tab, header.back)
		.OffsetByCopy(bounds.left, bounds.top);
	BRect tab = DrawYellowTab(view, frame.left,
		frame.bottom - (frame.bottom == tabBottom ? 1 : 0), header.tab,
		header.back);
	BRect row(bounds.left, rowTop, bounds.right, tabBottom - 1);

	if (header.actionIcon != kIconNone) {
		float size = 24 * unit;
		BRect action(bounds.right - 16 * unit - size, row.top,
			bounds.right - 16 * unit, row.bottom);
		view->SetHighColor(kBlueText);
		DrawIcon(view, header.actionIcon, BPoint(action.left + size / 2,
			(action.top + action.bottom) / 2), 24);
		if (actionFrame != NULL)
			*actionFrame = action.InsetByCopy(-16 * unit, -8 * unit);
	} else if (header.action != NULL) {
		SetFont(view, 17, kWeightBold);
		float width = view->StringWidth(header.action);
		BRect action(bounds.right - 16 * unit - width, row.top,
			bounds.right - 16 * unit, row.bottom);
		view->SetHighColor(kBlueText);
		DrawText(view, header.action, action, 2);
		if (actionFrame != NULL)
			*actionFrame = action.InsetByCopy(-16 * unit, -8 * unit);
	}

	if (header.title != NULL) {
		view->SetHighColor(kInk);
		SetFont(view, 30, kWeightBold);
		DrawText(view, header.title, BRect(bounds.left + 16 * unit,
			tabBottom + 8 * unit, bounds.right - 16 * unit,
			bounds.top + height - 4 * unit));
	}
	return tab.InsetByCopy(-12 * unit, -10 * unit);
}


//	#pragma mark - lists


/*!	The upper case label above a group of rows, in \a rect (its height is
	SectionHeight()).
*/
static inline float
SectionHeight()
{
	return floorf(40 * Unit());
}


static inline void
DrawSection(BView* view, BRect rect, const char* label)
{
	float unit = Unit();
	view->SetHighColor(kSurface);
	view->FillRect(rect);
	BString text(label);
	text.ToUpper();
	view->SetHighColor(kMuted);
	SetFont(view, 13, kWeightBold);
	view->DrawString(text.String(), BPoint(rect.left + 16 * unit,
		rect.bottom - 8 * unit));
}


static inline float
RowHeight(bool twoLines = false)
{
	return floorf((twoLines ? 64 : 56) * Unit());
}


struct Row {
	const char*	title;
	const char*	subtitle;	// second line, or NULL
	const char*	value;		// right aligned, muted, or NULL
	Icon		icon;		// leading icon chip
	rgb_color	iconColor;
	int			iconLevel;	// kIconWifi: lit arcs
	BBitmap*	bitmap;		// leading app icon instead of a chip
	bool		chevron;
	int			toggle;		// -1 none, 0 off, 1 on
	bool		selected;	// be-blue, white text
	bool		pressed;
	bool		link;		// a text button row: blue text, no icon
	bool		first;		// no hairline above
	rgb_color	titleColor;

	Row()
		:
		title(""), subtitle(NULL), value(NULL), icon(kIconNone),
		iconColor(kBlue), iconLevel(3), bitmap(NULL), chevron(false), toggle(-1),
		selected(false), pressed(false), link(false), first(false),
		titleColor(kInk)
	{
	}
};


/*!	The BeOS switch: a sunken track, yellow when on, with a raised thumb. */
static inline void
DrawSwitch(BView* view, BRect frame, bool on)
{
	float unit = Unit();
	float radius = frame.Height() / 2;
	view->SetHighColor(on ? kYellow : kSunken);
	view->FillRoundRect(frame, radius, radius);
	view->SetHighColor(on ? make_color(178, 143, 0) : kLine);
	// the thumb: white when on, a raised grey when off
	view->SetPenSize(std::max(1.0f, floorf(unit / 2)));
	view->StrokeRoundRect(frame, radius, radius);
	view->SetPenSize(1);
	float size = frame.Height() - 4 * unit;
	BRect thumb(0, 0, size, size);
	thumb.OffsetTo(on ? frame.right - 2 * unit - size : frame.left + 2 * unit,
		frame.top + 2 * unit);
	view->SetHighColor(kLine);
	view->FillEllipse(thumb.OffsetByCopy(0, unit));
	view->SetHighColor(on ? kWhite : kMuted);
	view->FillEllipse(thumb);
}


static inline void
DrawRow(BView* view, BRect rect, const Row& row)
{
	float unit = Unit();
	rgb_color background = row.selected ? kBlue
		: row.pressed ? kSunken : kRaised;
	view->SetHighColor(background);
	view->FillRect(rect);
	if (!row.first)
		FillLine(view, rect.top, rect.left, rect.right);

	float left = rect.left + 16 * unit;
	float right = rect.right - 16 * unit;
	float iconSize = floorf(32 * unit);
	if (row.icon != kIconNone || row.bitmap != NULL) {
		BRect icon(left, 0, left + iconSize - 1, iconSize - 1);
		icon.OffsetTo(left, floorf(rect.top + (rect.Height() - iconSize) / 2));
		if (row.bitmap != NULL) {
			view->SetDrawingMode(B_OP_ALPHA);
			view->SetBlendingMode(B_PIXEL_ALPHA, B_ALPHA_OVERLAY);
			view->DrawBitmap(row.bitmap, row.bitmap->Bounds(), icon,
				B_FILTER_BITMAP_BILINEAR);
			view->SetDrawingMode(B_OP_COPY);
		} else
			DrawIconChip(view, icon, row.iconColor, row.icon, kWhite,
				row.iconLevel);
		left += iconSize + 16 * unit;
	}

	rgb_color ink = row.selected ? kOnBlue : row.titleColor;
	rgb_color muted = row.selected ? kOnBlue : kMuted;
	float cy = rect.top + rect.Height() / 2;

	if (row.chevron) {
		view->SetHighColor(muted);
		DrawIcon(view, kIconChevron, BPoint(right - 6 * unit, cy), 16);
		right -= 24 * unit;
	}
	if (row.toggle >= 0) {
		BRect toggle(right - 51 * unit, cy - 15 * unit, right, cy + 15 * unit);
		DrawSwitch(view, toggle, row.toggle != 0);
		right = toggle.left - 12 * unit;
	}
	if (row.value != NULL) {
		view->SetHighColor(muted);
		SetFont(view, 16);
		float width = std::min(view->StringWidth(row.value),
			(right - left) / 2);
		DrawText(view, row.value, BRect(right - width, rect.top, right,
			rect.bottom), 2);
		right -= width + 12 * unit;
	}

	if (row.subtitle != NULL) {
		SetFont(view, 17, row.link ? kWeightBold : kWeightPlain);
		view->SetHighColor(row.link ? kBlueText : ink);
		DrawText(view, row.title, BRect(left, rect.top + 8 * unit, right,
			cy + 2 * unit));
		SetFont(view, 13);
		view->SetHighColor(muted);
		DrawText(view, row.subtitle, BRect(left, cy + 2 * unit, right,
			rect.bottom - 8 * unit));
	} else {
		SetFont(view, 17, row.link ? kWeightBold : kWeightPlain);
		view->SetHighColor(row.link && !row.selected ? kBlueText : ink);
		DrawText(view, row.title, BRect(left, rect.top, right, rect.bottom));
	}
}


/*!	Closes a group: the hairline under its last row. */
static inline void
EndGroup(BView* view, float y, float left, float right)
{
	FillLine(view, y, left, right);
}


//	#pragma mark - buttons and sheets


enum {
	kButtonNormal = 0,
	kButtonPrimary,
	kButtonDanger
};


static inline void
DrawButton(BView* view, BRect rect, const char* label, int kind = kButtonNormal,
	bool pressed = false)
{
	float unit = Unit();
	rgb_color fill = kind == kButtonPrimary ? (pressed ? kNavy : kBlue)
		: kind == kButtonDanger ? kRed : (pressed ? kSunken : kRaised);
	view->SetHighColor(fill);
	view->FillRoundRect(rect, 3 * unit, 3 * unit);
	view->SetHighColor(kind == kButtonPrimary ? kNavy
		: kind == kButtonDanger ? make_color(138, 31, 31) : kLine);
	view->SetPenSize(std::max(1.0f, floorf(unit / 2)));
	view->StrokeRoundRect(rect, 3 * unit, 3 * unit);
	view->SetPenSize(1);
	BRect inner = rect.InsetByCopy(unit, unit);
	if (kind == kButtonNormal)
		StrokeBevel(view, inner, pressed);
	else
		StrokeBevel(view, inner, pressed, tint_color(fill, B_LIGHTEN_1_TINT),
			tint_color(fill, B_DARKEN_2_TINT));
	view->SetHighColor(kind == kButtonNormal ? kInk : kWhite);
	SetFont(view, 17, kWeightBold);
	DrawText(view, label, rect, 1);
}


/*!	A sunken text field showing \a text (or \a placeholder, muted). */
static inline void
DrawField(BView* view, BRect rect, const char* text, const char* placeholder,
	bool focus)
{
	float unit = Unit();
	if (focus) {
		view->SetHighColor(kYellow);
		view->FillRoundRect(rect.InsetByCopy(-3 * unit, -3 * unit), 4 * unit,
			4 * unit);
	}
	view->SetHighColor(kField);
	view->FillRoundRect(rect, 3 * unit, 3 * unit);
	StrokeBevel(view, rect, true);
	SetFont(view, 17);
	bool empty = text == NULL || text[0] == '\0';
	view->SetHighColor(empty ? kMuted : kInk);
	DrawText(view, empty ? placeholder : text,
		rect.InsetByCopy(12 * unit, 0));
}


/*!	Dims \a rect: what lies behind a sheet. */
static inline void
DrawScrim(BView* view, BRect rect)
{
	view->SetDrawingMode(B_OP_ALPHA);
	view->SetBlendingMode(B_CONSTANT_ALPHA, B_ALPHA_OVERLAY);
	view->SetHighColor(make_color(0, 0, 0, 115));
	view->FillRect(rect);
	view->SetDrawingMode(B_OP_COPY);
}


/*!	A square bottom sheet in \a rect: raised surface, a hairline and a soft
	edge above, the grabber, and \a title. Returns where its content goes.
*/
static inline BRect
DrawSheet(BView* view, BRect rect, const char* title)
{
	float unit = Unit();
	// the one soft shadow: a few steps of darkening above the edge
	view->SetDrawingMode(B_OP_ALPHA);
	view->SetBlendingMode(B_CONSTANT_ALPHA, B_ALPHA_OVERLAY);
	for (int i = 1; i <= 4; i++) {
		view->SetHighColor(make_color(0, 0, 0, 16));
		view->FillRect(BRect(rect.left, rect.top - i * 2 * unit, rect.right,
			rect.top - 1));
	}
	view->SetDrawingMode(B_OP_COPY);
	view->SetHighColor(kRaised);
	view->FillRect(rect);
	FillLine(view, rect.top, rect.left, rect.right);
	float cx = rect.left + rect.Width() / 2;
	view->SetHighColor(kLine);
	view->FillRoundRect(BRect(cx - 18 * unit, rect.top + 8 * unit,
		cx + 18 * unit, rect.top + 13 * unit), 3 * unit, 3 * unit);
	float top = rect.top + 20 * unit;
	if (title != NULL) {
		view->SetHighColor(kInk);
		SetFont(view, 18, kWeightBold);
		DrawText(view, title, BRect(rect.left + 16 * unit, top,
			rect.right - 16 * unit, top + 28 * unit));
		top += 40 * unit;
	}
	return BRect(rect.left + 16 * unit, top, rect.right - 16 * unit,
		rect.bottom - 16 * unit);
}


//	#pragma mark - quick settings


/*!	A quick settings tile: a flat square in a grid without gaps, the line
	icon over its label. On: be-yellow with black ink; off: the raised grey
	with the BeOS bevel. Pressed sinks it (the bevel turns).
*/
static inline void
DrawQuickTile(BView* view, BRect rect, Icon icon, const char* label, bool on,
	bool pressed = false)
{
	float unit = Unit();
	rgb_color fill = on ? kYellow : (pressed ? kSunken : kRaised);
	if (on && pressed)
		fill = tint_color(kYellow, B_DARKEN_1_TINT);
	view->SetHighColor(fill);
	view->FillRect(rect);
	if (on) {
		StrokeBevel(view, rect, pressed, make_color(255, 232, 140),
			make_color(178, 143, 0));
	} else
		StrokeBevel(view, rect, pressed);
	view->SetHighColor(kLine);
	view->SetPenSize(std::max(1.0f, floorf(unit / 2)));
	view->StrokeRect(rect);
	view->SetPenSize(1);

	rgb_color ink = on ? kOnYellow : kInk;
	float cx = rect.left + rect.Width() / 2;
	view->SetHighColor(ink);
	DrawIcon(view, icon, BPoint(cx, rect.top + rect.Height() * 0.4f), 24);
	view->SetHighColor(ink);
	SetFont(view, 12, kWeightBold);
	DrawText(view, label, BRect(rect.left + 2 * unit, rect.top
		+ rect.Height() * 0.62f, rect.right - 2 * unit,
		rect.bottom - 6 * unit), 1);
}


/*!	A level slider: a sunken track filled with be-blue up to \a level
	(0 to 1), \a icon at its start.
*/
static inline void
DrawSlider(BView* view, BRect rect, float level, Icon icon)
{
	float unit = Unit();
	view->SetHighColor(kSunken);
	view->FillRoundRect(rect, 3 * unit, 3 * unit);
	BRect fill = rect;
	fill.right = floorf(rect.left + (rect.Width() + 1)
		* std::min(1.0f, std::max(0.0f, level)) - 1);
	if (fill.right > fill.left) {
		view->SetHighColor(kBlue);
		view->FillRoundRect(fill, 3 * unit, 3 * unit);
	}
	StrokeBevel(view, rect, true);
	view->SetHighColor(level > 0.08f ? kOnBlue : kInk);
	DrawIcon(view, icon, BPoint(rect.left + 18 * unit,
		rect.top + rect.Height() / 2), 18);
}


/*!	The grabber: the short bar that says a sheet can be pulled. */
static inline void
DrawGrabber(BView* view, float cx, float y)
{
	float unit = Unit();
	view->SetHighColor(kLine);
	view->FillRoundRect(BRect(cx - 18 * unit, y, cx + 18 * unit,
		y + 5 * unit - 1), 3 * unit, 3 * unit);
}


//	#pragma mark - launcher


// The launcher stands on be-navy, the same in both themes
static const rgb_color kLauncher = {0, 51, 102, 255};


/*!	The "something runs" mark: the be-yellow square of the status bar,
	\a points wide, centred on \a center.
*/
static inline void
DrawRunMark(BView* view, BPoint center, float points = 8)
{
	float size = floorf(points * Unit());
	BRect mark(0, 0, size - 1, size - 1);
	mark.OffsetTo(floorf(center.x - size / 2), floorf(center.y - size / 2));
	view->SetHighColor(kYellow);
	view->FillRect(mark);
}


/*!	A launcher entry: the app icon (or \a fallback in a chip) on the
	launcher's navy, its name under it. A running app's name is bold with
	the run mark before it. No plate behind the icon: the launcher is not a
	wall of tiles. While \a pressed the icon sinks in a little (smaller by
	an eighth) and the name turns be-yellow.
*/
static inline void
DrawLauncherIcon(BView* view, BRect cell, BBitmap* icon, Icon fallback,
	rgb_color fallbackColor, const char* label, bool running,
	bool pressed = false)
{
	float unit = Unit();
	float full = floorf(56 * unit);
	float size = pressed ? floorf(full * 7 / 8) : full;
	BRect where(0, 0, size - 1, size - 1);
	where.OffsetTo(floorf(cell.left + (cell.Width() - size) / 2),
		floorf(cell.top + 6 * unit + (full - size) / 2));
	if (icon != NULL) {
		view->SetDrawingMode(B_OP_ALPHA);
		view->SetBlendingMode(B_PIXEL_ALPHA, B_ALPHA_OVERLAY);
		view->DrawBitmap(icon, icon->Bounds(), where,
			B_FILTER_BITMAP_BILINEAR);
		view->SetDrawingMode(B_OP_COPY);
	} else {
		BRect chip = where.InsetByCopy(4 * unit, 4 * unit);
		view->SetHighColor(fallbackColor);
		view->FillRect(chip);
		StrokeBevel(view, chip, false, tint_color(fallbackColor,
			B_LIGHTEN_1_TINT), tint_color(fallbackColor, B_DARKEN_2_TINT));
		view->SetHighColor(kWhite);
		DrawIcon(view, fallback, BPoint(chip.left + chip.Width() / 2,
			chip.top + chip.Height() / 2), 28);
	}

	SetFont(view, 13, running ? kWeightBold : kWeightPlain);
	float textWidth = view->StringWidth(label);
	float mark = running ? 12 * unit : 0;
	float left = floorf(cell.left + (cell.Width() - textWidth - mark) / 2);
	float bottom = cell.top + 6 * unit + full - 1;
	BRect line(left, bottom + 6 * unit, cell.right, bottom + 26 * unit);
	if (running)
		DrawRunMark(view, BPoint(left + 3 * unit, line.top + line.Height() / 2),
			6);
	view->SetHighColor(pressed ? kYellow : kWhite);
	SetFont(view, 13, running ? kWeightBold : kWeightPlain);
	DrawText(view, label, BRect(left + mark, line.top, cell.right,
		line.bottom));
}


/*!	The home indicator bar at the bottom of tall screens. */
static inline void
DrawHomeIndicator(BView* view, rgb_color color = kInk)
{
	if (SafeTop() <= 0)
		return;
	float unit = Unit();
	BRect bounds = view->Bounds();
	float cx = bounds.left + bounds.Width() / 2;
	view->SetHighColor(color);
	view->FillRoundRect(BRect(cx - 67 * unit, bounds.bottom - 13 * unit,
		cx + 67 * unit, bounds.bottom - 8 * unit), 3 * unit, 3 * unit);
}


}	// namespace renku


#endif	// RENKU_MOBILE_UI_H
