// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <vector>

#include <QAbstractButton>
#include <QColor>
#include <QFont>
#include <QFontMetrics>
#include <QIcon>
#include <QLabel>
#include <QPixmap>
#include <QPointF>
#include <QRectF>
#include <QString>
#include <QStringList>
#include <QWidget>

#include "Core/Orca/Games/Brawl/ReplayArt.h"
#include "Core/Orca/NameFit.h"

class QEvent;
class QImage;
class QMessageBox;
class QPaintEvent;
class QPainter;
class QPalette;

// What the home screen and the windows that look like it share: the tint the player may choose, the
// names' font and how its letters are drawn, the background picture, and the panels' look.
namespace HomeLook
{
// Where the background picture's middle is, as a part of a window's height: the middle of the home
// screen's ring in its drawing (ButtonGrid.cpp checks that it still is).
constexpr double BACK_MIDDLE = 304.0 / 692;
// A panel over the background picture: this much of the window's own colour, with these corners.
constexpr double PANEL_ALPHA = 0.85;
constexpr double CORNER = 8.0;

// The colour `part` of the way from a to b.
QColor Mix(const QColor& a, const QColor& b, double part);

// Writes in the painter's pen color, in NameFont(pixels), with small capitals whose lines are as
// thick as the first letter's (a font makes them by shrinking its large ones, lines included).
void DrawLines(QPainter* painter, const QRectF& place, const QStringList& lines, int pixels,
               Qt::Alignment across = Qt::AlignHCenter);
// One name: on a face that is not broad, and too narrow for it, each word takes its own line.
void DrawName(QPainter* painter, const QRectF& place, const QString& name, int pixels, bool broad,
              Qt::Alignment across = Qt::AlignHCenter);

// The tint "Cove" (Warm) is warm, as from a night light at 70 %: these parts of the green and the
// blue are left.
constexpr double WARM_GREEN = 0.69;
constexpr double WARM_BLUE = 0.38;

QColor Tint(bool warm, int red, int green, int blue, int alpha = 255);

// The names: bold small capitals. Arial has the same shapes and widths where Liberation Sans is not
// installed.
QFont NameFont(int pixels);
// A user's name on a button in that style: the same letters as the user typed them, no small
// capitals (owner, 2026-12-25: "so users can see lowercase differences").
QFont TypedFont(int pixels);
void DrawTyped(QPainter* painter, const QRectF& place, const QString& name, int pixels);

bool IsDark(const QPalette& palette);
// The tint the player chose (Interface settings, "Tint"): Cove tints, Aperture does not, whether
// the style is light or dark.
bool Warm();

// The warm tint over everything painted in `place` so far.
void PaintWarm(QPainter* painter, const QRectF& place);

// The background of a window: `light` (Sys\Resources\home_light.png, round, its rim at LIGHT_RIM of
// half its width) around `middle`, a tenth larger than what brings its rim to the corner of `place`
// farthest from there, on a near-black violet; with `warm` the warm tint over it.
void PaintBack(QPainter* painter, const QRectF& place, const QImage& light, bool warm, QPointF middle);
// The same, around the middle of `place`.
void PaintBack(QPainter* painter, const QRectF& place, const QImage& light, bool warm);

// ---- What stands on the background picture (the Spectate window, the Replays page) ----

// The app's own dark style (dark.qss) gives every plain widget and every list a filled background
// and lists a frame, which the palette cannot take away: the picture behind would be covered. A
// rule for this one widget, by its name, takes both away; its children keep the style's.
void SeeThrough(QWidget* widget, const QString& name);
// The same for a line of text that stands on a panel: the dark style would put its own filled
// strip behind it.
void NoStrip(QWidget* widget, const QString& name);
// The name of a plain widget that only holds others on a Panel made with `clear_inside`.
extern const char* const CLEAR_NAME;

// A panel in the window's own colour, the picture behind it showing through a little: what stands
// on it has the theme's usual colours and stays readable in each theme.
class Panel : public QWidget
{
public:
  // `clear_inside`: every label on it, and every plain widget named CLEAR_NAME, loses the dark
  // style's filled strip.
  explicit Panel(bool clear_inside = false);

protected:
  void paintEvent(QPaintEvent* event) override;
};

// A sentence on a panel of its own, in the middle of a list (`over`) that has nothing to show;
// hidden while it has nothing to say. It is a label beside the list, in the same parent, so a
// screen reader finds its text: of a list's own children it is told the rows only.
class Note final : public QLabel
{
public:
  explicit Note(QWidget* over);
  void Say(const QString& text);

protected:
  void paintEvent(QPaintEvent* event) override;
  bool eventFilter(QObject* watched, QEvent* event) override;

private:
  void Place();

  QWidget* const m_over;
};

// One of a row of choices of which only one is on at a time (the Spectate window's modes, the
// Replays page's lists), in the letters of the home screen's buttons.
class ModeButton final : public QAbstractButton
{
public:
  explicit ModeButton(const QString& name);

  QSize sizeHint() const override;
  QSize minimumSizeHint() const override;

protected:
  void paintEvent(QPaintEvent* event) override;
};

// ---- The marks in front of a button's name: a check mark for "OK", an X for "Close" ----

// A check mark as a picture, drawn as a shape (no letter of a font) in `color`.
QIcon CheckIcon(const QColor& color);
// The same for a home-style button (RaisedButton): in the grey of the themes' own pictures, which
// that button lifts on a dark face.
QIcon CheckIcon();
// A person: a head over shoulders, on a square of 24 units, left of its middle; the sign that says
// what is done with the person stands at the top right (a friend's cell has a red minus there).
void DrawPerson(QPainter* painter, const QColor& color);
void DrawPersonPlus(QPainter* painter, const QColor& person, const QColor& sign);
// The person with a plus, for a home-style button ("Add Friends"), in the check mark's grey.
QIcon PersonPlusIcon();
// The X of the Spectate and Replays windows' Close button: the style's own.
QIcon CloseIcon(const QWidget* styled);

// Marks `window` as one of Subspace's own (the account windows, With Friends, With Anyone): the
// message boxes it opens get the check mark in front of "OK" (owner, 2026-12-25: "add checkmark
// in front of "OK" text on buttons"). Dolphin's inherited windows are not marked and stay as
// they were.
void MarkOwnWindow(QWidget* window);
// Puts the check mark in front of the OK button of `box`, when `parent` stands in a marked
// window (or `always`). No other button is touched.
void MarkOk(QMessageBox* box, const QWidget* parent, bool always = false);

// ---- A list's row as a panel of its own ("cell"): a game of the Spectate window, a replay ----

// Around the panel within its row, and around what stands in the panel.
constexpr int CELL_SIDE = 4;
constexpr int CELL_BETWEEN = 2;
constexpr int CELL_PAD = 8;
constexpr int CELL_COLUMN_GAP = 10;
// The stage's picture at the cell's left: the replay list's (MenCollReplaySt.NN, 112x88), shown at
// that size, not scaled. A narrower one (104x88) stands at its own size in the middle of that
// place. The larger pictures of the stage select screen (176x176) are a switch in
// Core/Orca/Games/Brawl/ReplayArt.cpp (STAGE_ART_PREVIEWS); with it on, these two are 176.
constexpr int STAGE_W = Orca::UX::ReplayArt::STAGE_ART_W;
constexpr int STAGE_H = Orca::UX::ReplayArt::STAGE_ART_H;
// A row is as high as the stage's picture and what is around it.
constexpr int CELL_ROW_H = STAGE_H + 2 * CELL_PAD + 2 * CELL_BETWEEN;
// The disc's replay portraits are 64x24 and shown at that size: enlarged they look soft.
constexpr int FACE_W = 64;
constexpr int FACE_H = 24;
constexpr int FACE_NAME_GAP = 2;
// The players' names are this much larger than the cell's other letters (the facts): the cell is
// high enough for it. With the usual 9 point letters, 12 point (16 pixels at 100 %).
constexpr double CELL_NAME_SCALE = 4.0 / 3.0;
// A player's small icon beside the name where there are no portraits, and the stocks left.
constexpr int CELL_ICON = 24;
constexpr int CELL_ICON_GAP = 6;
// A stock is drawn at its picture's own size (the disc's are not squeezed). CELL_STOCK is the
// room a row keeps for them while there is no picture; none is drawn wider than a portrait.
constexpr int CELL_STOCK = 16;
constexpr int CELL_STOCK_MOST = FACE_W;
constexpr int CELL_MOST_STOCKS = 3;

struct Cell
{
  // The panel within the row, and the colours of what stands on it.
  QRectF panel;
  QColor window;
  QColor accent;
  QColor letters;
  QColor quiet;
};

// Draws the row's panel. `colors`: the window's, not the list's own (the rule that makes a list
// see-through turns its own Window colour into "nothing"). A row that is not `usable` is quieter.
Cell PaintCell(QPainter* painter, const QRectF& row, const QPalette& colors, bool selected,
               bool hovered, bool usable = true);

// Within `place`, as large as it fits but never enlarged, its middle on the middle.
QRectF Fitted(const QPixmap& picture, const QRectF& place);

// The stage's picture at the cell's left, at its own size (never enlarged, and on whole pixels so
// that it stays sharp), or `words` in its place when there is no picture and `words` is not
// empty. Returns where the next column begins; `left` when nothing was drawn.
double PaintCellStage(QPainter* painter, const Cell& cell, const QFont& font, double left,
                      const QPixmap& stage, const QString& words = QString());
// Where that picture is in a row (for its tool tip).
QRectF CellStagePlace(const QRectF& row);

// The least room the players of a cell need in their one line: `players` portraits and `versus`
// between them (their names cut as far as it goes).
int CellPlayersLeast(const QFont& font, const QString& versus, int players = 4);

// The width the facts' column needs for these lines (the first one bold; empty ones do not
// count): its longest line, and no more than the column's upper limit.
int CellFactsWidth(const QFont& font, const QStringList& facts);

// Lines of facts at the cell's right edge, the first one bold, left-aligned in a column that is
// only as wide as its longest line; each is cut to its room. `column`: the widest CellFactsWidth
// of the list's rows, so that the facts of every row begin at the same place (0: this cell's own
// lines alone). Returns where the column left of them ends. `players_least` (CellPlayersLeast):
// in a narrow cell the facts give way to that much room beside the stage's picture, so that
// players and facts never stand on each other; in every row alike, whatever it holds.
double PaintCellFacts(QPainter* painter, const Cell& cell, const QFont& font, double left,
                      double right, const QStringList& facts, int players_least = 0,
                      int column = 0);

struct CellPlayer
{
  QString name;
  // The portrait; the name stands under it. Where no player of the cell has one, `icon` (if any)
  // stands beside the name instead.
  QPixmap face;
  QPixmap icon;
  // The stocks left, drawn under the name with `stock` when the cell has a row for them.
  QPixmap stock;
  int stocks = 0;
  bool bold = true;
  // "vs." stands before this player (never before the first); otherwise a gap: a team mate.
  bool versus = true;
  // Written after the stocks (a replay's percent and ledge grabs), and its short form.
  QString note;
  QString note_short;
};

// The size a stock's picture is drawn at: its own, or smaller only where it is wider than a
// portrait (CELL_STOCK_MOST). No picture: nothing.
QSizeF StockSize(const QPixmap& stock);

// The font of the players' names in a cell whose other letters are in `font`: CELL_NAME_SCALE
// times as large.
QFont CellNameFont(const QFont& font);

// `name` as it is written in `room` pixels: whole when it fits, otherwise its first letters and
// three dots ("verylong..."), as few letters as needed but never fewer than one.
QString CutName(const QString& name, const QFontMetrics& metrics, int room);

// The room every column of a list keeps for what stands under a name, whether a player has it or
// not: three stocks (the width of the widest), and the longest usual note and its short form.
struct CellReserve
{
  int stock_width = CELL_STOCK;
  QString note;
  QString note_short;
};

// The columns of a list whose rows have a line of stocks: player i of every row stands in column
// i. The widths are those of the widest name (or reserve) in `rows`, the gaps are all alike, and
// `room` is the width the rows have for their players. For PaintCellPlayers.
Orca::NameFit::Columns CellPlayersColumns(const QFont& font,
                                          const std::vector<std::vector<CellPlayer>>& rows,
                                          const QString& versus, const CellReserve& reserve,
                                          int room);

// The players between `left` and `right`, always in ONE line: each one's portrait over the name,
// `versus` between them on the names' line. With `stock_row` the stocks left stand under the
// names, each at its picture's own size, their bottoms on one line, in a row `stock_line` high.
// `font` is the cell's (the facts'); the names are written in CellNameFont(font). Where the line
// has no room for every name in full, names are cut with dots (CutName), the longest first so
// that short ones stay whole (Orca::NameFit::Share); no portrait and no `versus` is left out.
// The gaps between the players grow with the room the line has left, each up to
// Orca::NameFit::GAP_MOST, and are at their smallest when a name is cut (Orca::NameFit::Gaps).
// With `stock_row` each player's note stands beside the stocks: every note whole, or every one in
// its short form, or none, so that no name is ever cut for them.
// `columns`: the list's (CellPlayersColumns), so that the players of all its rows stand under each
// other; without it the row is laid out for itself alone.
void PaintCellPlayers(QPainter* painter, const Cell& cell, const QFont& font, double left,
                      double right, const std::vector<CellPlayer>& players, const QString& versus,
                      bool stock_row = false, int stock_line = CELL_STOCK,
                      const Orca::NameFit::Columns* columns = nullptr);

// The least height of a row whose cell holds the stage's picture, `fact_lines` lines of facts and
// the players. `metrics`: of the cell's font (the facts').
int CellRowHeight(const QFontMetrics& metrics, int fact_lines, bool stock_row = false,
                  int stock_line = CELL_STOCK);
}  // namespace HomeLook
