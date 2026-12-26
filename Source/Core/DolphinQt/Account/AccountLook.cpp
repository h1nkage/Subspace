// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#include "DolphinQt/Account/AccountLook.h"

#include <algorithm>

#include <QAbstractItemView>
#include <QAction>
#include <QBoxLayout>
#include <QEvent>
#include <QFrame>
#include <QLabel>
#include <QListWidget>
#include <QPaintEvent>
#include <QPainter>
#include <QPalette>
#include <QPointF>
#include <QRectF>
#include <QSizeF>
#include <QSizePolicy>
#include <QVariant>
#include <QWidget>

#include "Common/FileUtil.h"
#include "DolphinQt/ButtonGrid.h"
#include "DolphinQt/HomeLook.h"

namespace AccountLook
{
namespace
{
constexpr int TITLE_PIXELS = 26;
// An action made by AddButton keeps its button under this name.
constexpr char BUTTON_PROPERTY[] = "account_button";

class Title final : public QWidget
{
public:
  explicit Title(const QString& text) : m_text(text)
  {
    setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    HomeLook::SeeThrough(this, QStringLiteral("account_title"));
  }

  QSize sizeHint() const override { return {200, TITLE_PIXELS + 12}; }

protected:
  void paintEvent(QPaintEvent*) override
  {
    QPainter painter(this);
    painter.setRenderHint(QPainter::Antialiasing);
    painter.setFont(HomeLook::NameFont(TITLE_PIXELS));
    // The background picture is dark in every theme: the letters of the home screen's buttons.
    painter.setPen(HomeLook::Tint(HomeLook::Warm(), 244, 240, 255));
    painter.drawText(rect(), Qt::AlignCenter, m_text);
  }

private:
  const QString m_text;
};
}  // namespace

Window::Window(QWidget* parent) : QDialog(parent)
{
  // The home screen's background, which comes with the app.
  m_light = QImage(QString::fromStdString(File::GetSysDirectory() + "Resources/home_light.png"))
                .convertToFormat(QImage::Format_RGB32);
}

void Window::paintEvent(QPaintEvent*)
{
  const double dpr = devicePixelRatioF();
  const QSize pixels = (QSizeF(size()) * dpr).toSize();
  const bool warm = HomeLook::Warm();
  if (m_back.size() != pixels || m_back_warm != warm)
  {
    m_back_warm = warm;
    m_back = QPixmap(pixels);
    m_back.setDevicePixelRatio(dpr);
    QPainter painter(&m_back);
    painter.setRenderHint(QPainter::SmoothPixmapTransform);
    const QRectF place(rect());
    HomeLook::PaintBack(&painter, place, m_light, warm,
                        QPointF(place.center().x(), place.height() * HomeLook::BACK_MIDDLE));
  }
  QPainter(this).drawPixmap(0, 0, m_back);
}

void Window::changeEvent(QEvent* event)
{
  QDialog::changeEvent(event);
  if (event->type() == QEvent::PaletteChange || event->type() == QEvent::StyleChange)
  {
    m_back = {};
    update();
  }
}

QWidget* NewTitle(const QString& text)
{
  return new Title(text);
}

QAction* AddButton(QBoxLayout* layout, QObject* owner, const QString& text)
{
  auto* const action = new QAction(text, owner);
  auto* const button = new RaisedButton(action, true);
  layout->addWidget(button);
  // For ButtonsWidth.
  action->setProperty(BUTTON_PROPERTY, QVariant::fromValue<QWidget*>(button));
  // The button takes the action's text and whether it can be pressed by itself; not whether it
  // is shown. Not before it stands in a window: shown without one it would be a window itself.
  QObject::connect(action, &QAction::changed, button, [action, button] {
    if (button->parentWidget())
      button->setVisible(action->isVisible());
  });
  return action;
}

int ButtonsWidth(const QList<QAction*>& buttons, int spacing)
{
  int width = 0;
  int count = 0;
  for (const QAction* const action : buttons)
  {
    const QWidget* const button =
        action ? action->property(BUTTON_PROPERTY).value<QWidget*>() : nullptr;
    if (!button)
      continue;
    width += button->sizeHint().width();
    ++count;
  }
  return width + std::max(0, count - 1) * std::max(0, spacing);
}

void FitHeight(QWidget* window)
{
  QLayout* const layout = window ? window->layout() : nullptr;
  if (!layout)
    return;
  layout->activate();
  const int width = std::max(window->width(), window->minimumWidth());
  const int needed = layout->hasHeightForWidth() ? layout->totalHeightForWidth(width) :
                                                   layout->totalMinimumSize().height();
  window->setMinimumHeight(needed);
  if (window->height() < needed)
    window->resize(width, needed);
}

void OnPanel(QListWidget* list, const QString& name)
{
  list->setFrameShape(QFrame::NoFrame);
  list->setEditTriggers(QAbstractItemView::NoEditTriggers);
  list->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);
  list->setVerticalScrollMode(QAbstractItemView::ScrollPerPixel);
  list->viewport()->setAutoFillBackground(false);
  QPalette clear = list->palette();
  clear.setColor(QPalette::Base, Qt::transparent);
  list->setPalette(clear);
  HomeLook::SeeThrough(list, name);
}

QLabel* NewLine(const QString& name)
{
  auto* const line = new QLabel;
  line->setTextFormat(Qt::PlainText);
  line->setWordWrap(true);
  HomeLook::NoStrip(line, name);
  return line;
}
}  // namespace AccountLook
