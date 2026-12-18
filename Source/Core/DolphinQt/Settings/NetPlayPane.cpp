// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#include "DolphinQt/Settings/NetPlayPane.h"

#include <algorithm>
#include <array>
#include <string>
#include <utility>

#include <QGridLayout>
#include <QComboBox>
#include <QEvent>
#include <QGroupBox>
#include <QHelpEvent>
#include <QHBoxLayout>
#include <QLabel>
#include <QPixmap>
#include <QRadioButton>
#include <QStyle>
#include <QStyleOption>
#include <QToolTip>
#include <QVBoxLayout>

#include "Common/FileUtil.h"
#include "Core/Config/NetplaySettings.h"

#include "DolphinQt/Config/ConfigControls/ConfigBool.h"
#include "DolphinQt/Config/ConfigControls/ConfigChoice.h"
#include "DolphinQt/Config/ConfigControls/ConfigRadio.h"
#include "DolphinQt/Config/ConfigControls/ConfigSlider.h"

namespace
{
class TitleToolTip final : public QObject
{
public:
  using QObject::QObject;

  bool eventFilter(QObject* object, QEvent* event) override
  {
    if (event->type() != QEvent::ToolTip)
      return false;
    auto* box = static_cast<QGroupBox*>(object);
    QStyleOptionGroupBox option;
    option.initFrom(box);
    option.text = box->title();
    option.textAlignment = box->alignment();
    option.subControls = QStyle::SC_GroupBoxFrame | QStyle::SC_GroupBoxLabel;
    option.features = box->isFlat() ? QStyleOptionFrame::Flat : QStyleOptionFrame::None;
    option.lineWidth = 1;
    const QRect title =
        box->style()->subControlRect(QStyle::CC_GroupBox, &option, QStyle::SC_GroupBoxLabel, box);
    if (title.contains(static_cast<QHelpEvent*>(event)->pos()))
      return false;
    QToolTip::hideText();
    event->accept();
    return true;
  }
};
}

NetPlayPane::NetPlayPane(QWidget* parent) : QWidget(parent)
{
  CreateLayout();
}

void NetPlayPane::CreateLayout()
{
  auto* netplay_box = new QGroupBox(tr("Display Name Settings"));
  auto* netplay_layout = new QGridLayout();
  netplay_box->setLayout(netplay_layout);

  m_hud_names = new ConfigChoiceMap<int>({{tr("Below Character Names"), 3},
                                          {tr("Below Character Names, Add Background"), 2},
                                          {tr("Replace Character Names"), 0},
                                          {tr("Replace Character Names/Background"), 1},
                                          {tr("Do Not Display"), 4}},
                                         Config::NETPLAY_SUBSPACE_HUD_NAMES);
  m_hud_names->SetDescription(tr("Choose how/if you would like NetPlay Display Names displayed."));
  const std::array<std::pair<QString, QString>, 5> examples{{
      {tr("NetPlay Display Names are added below the HUD."),
       QStringLiteral("sd-below.png")},
      {tr("NetPlay Display Names are added below the HUD with a black Brawl logo as "
          "background."),
       QStringLiteral("sd-below-bg.png")},
      {tr("NetPlay Display Names replace character names on the HUD."),
       QStringLiteral("sd-replace.png")},
      {tr("NetPlay Display Names replace character names on the HUD, and a port-colored "
          "Brawl logo replaces the character name background texture."),
       QStringLiteral("sd-replace-bg.png")},
      {tr("NetPlay Display Names are not shown."), QStringLiteral("sd-proper.png")},
  }};
  m_names_image = new QLabel;
  m_names_text = new QLabel;
  m_names_text->setWordWrap(true);
  const auto show_example = [this, examples](int choice) {
    const auto& [text, image] = examples[static_cast<std::size_t>(std::clamp(choice, 0, 4))];
    m_names_image->setPixmap(QPixmap(
        QString::fromStdString(File::GetSysDirectory() + "Resources/") + image));
    m_names_text->setText(text);
  };
  show_example(m_hud_names->currentIndex());
  connect(m_hud_names, &QComboBox::currentIndexChanged, this, show_example);
  netplay_layout->addWidget(m_hud_names, 0, 0);
  netplay_layout->addWidget(m_names_image, 1, 0);
  netplay_layout->addWidget(m_names_text, 2, 0);

  auto* corner_box = new QGroupBox(tr("Personal Connection Display"));
  corner_box->setToolTip(
      tr("Refers to how your connection information in the top left is displayed."));
  corner_box->installEventFilter(new TitleToolTip(corner_box));
  auto* corner_layout = new QVBoxLayout();
  corner_box->setLayout(corner_layout);
  const auto add_check = [corner_layout](const QString& label, const Config::Info<bool>& setting,
                                         const QString& help) {
    auto* box = new ConfigBool(label, setting);
    box->SetTitle({});
    box->setToolTip(help);
    corner_layout->addWidget(box);
  };
  add_check(tr("Show Sprite"), Config::NETPLAY_SUBSPACE_CORNER_SPRITE,
            tr("Displays your ping with the classic Brawl sprite representation."));
  add_check(tr("Show FPS"), Config::NETPLAY_SUBSPACE_CORNER_FPS,
            tr("Displays how fast your emulator is running in frames per second (should be "
               "60fps)."));
  add_check(tr("Show Frame Time"), Config::NETPLAY_SUBSPACE_FRAME_MS,
            tr("Displays in milliseconds how long the slowest frame of the last second took to "
               "appear on your screen (~17ms is best).\nHigher values mean a frame was late, either "
               "from your computer slowing down or from waiting on another player's connection."));
  add_check(tr("Show Ping"), Config::NETPLAY_SUBSPACE_CORNER_PING,
            tr("Displays your connection speed with the slowest opponent in the room."));

  auto* ping_box = new QGroupBox(tr("HUD Connection Display"));
  ping_box->setToolTip(
      tr("Refers to the area below the HUD that shows you other players' connection strength."));
  ping_box->installEventFilter(new TitleToolTip(ping_box));
  auto* ping_layout = new QVBoxLayout();
  ping_box->setLayout(ping_layout);
  auto* ping_choices = new QHBoxLayout();
  m_ping_sprite = new ConfigRadioInt(tr("Show Sprite"), Config::NETPLAY_SUBSPACE_PING_DISPLAY, 0);
  m_ping_number = new ConfigRadioInt(tr("Show Number"), Config::NETPLAY_SUBSPACE_PING_DISPLAY, 1);
  m_ping_hidden =
      new ConfigRadioInt(tr("Do Not Display"), Config::NETPLAY_SUBSPACE_PING_DISPLAY, 2);
  m_ping_sprite->SetTitle({});
  m_ping_number->SetTitle({});
  m_ping_hidden->SetTitle({});
  ping_choices->addWidget(m_ping_sprite);
  ping_choices->addWidget(m_ping_number);
  ping_choices->addWidget(m_ping_hidden);
  ping_choices->addStretch();
  ping_layout->addLayout(ping_choices);
  m_ping_image = new QLabel;
  ping_layout->addWidget(m_ping_image);
  m_ping_text = new QLabel;
  m_ping_text->setWordWrap(true);
  ping_layout->addWidget(m_ping_text);
  const auto show_ping_text = [this] {
    const bool hidden = m_ping_hidden->isChecked();
    m_ping_image->setVisible(!hidden);
    m_ping_text->setVisible(!hidden);
    if (hidden)
      return;
    m_ping_image->setPixmap(QPixmap(
        QString::fromStdString(File::GetSysDirectory() + "Resources/") +
        (m_ping_number->isChecked() ? QStringLiteral("sd-connection-value.png") :
                                      QStringLiteral("sd-connection-sprite.png"))));
    m_ping_text->setText(
        m_ping_number->isChecked() ?
            tr("Shows you/your opponents' exact ping value in milliseconds.") :
            tr("Shows you/your opponents' ping with the classic Brawl sprite representation."));
  };
  show_ping_text();
  connect(m_ping_sprite, &QRadioButton::toggled, this, show_ping_text);
  connect(m_ping_number, &QRadioButton::toggled, this, show_ping_text);
  connect(m_ping_hidden, &QRadioButton::toggled, this, show_ping_text);

  auto* link_box = new QGroupBox(tr("Connection Settings"));
  auto* link_layout = new QVBoxLayout();
  link_box->setLayout(link_layout);
  auto* direct = new ConfigBool(tr("Connect directly to other players"),
                                Config::NETPLAY_SUBSPACE_DIRECT_LINKS);
  direct->SetTitle({});
  direct->setToolTip(tr("Connecting directly to other players (when possible) improves latency. "
                        "Disabling this option will force all your inputs to be relayed through "
                        "the room host, which may add lag."));
  link_layout->addWidget(direct);
  auto* stall_raise =
      new ConfigBool(tr("Raise my buffer if my connection causes stalls or gets slower"),
                     Config::NETPLAY_SUBSPACE_STALL_RAISE);
  stall_raise->SetTitle({});
  stall_raise->setToolTip(
      tr("Your automatic buffer goes up when:\n- after the first game of a match, your inputs "
         "reaching the other player late made their game pause (one frame more), or\n- your "
         "connection has been slower for 10 seconds (to the buffer that suits the new "
         "ping).\nOff: you are only told, and can raise your buffer yourself in Overrides."));
  link_layout->addWidget(stall_raise);
  stall_raise->setVisible(false);


  auto* boxes_box = new QGroupBox(tr("Training Settings"));
  auto* boxes_layout = new QVBoxLayout();
  boxes_box->setLayout(boxes_layout);
  auto* boxes_grid = new QGridLayout();
  boxes_layout->addLayout(boxes_grid);
  const auto add_check_row = [boxes_grid](const QString& label, const Config::Info<bool>& show,
                                          const QString& help) {
    const int row = boxes_grid->rowCount();
    auto* box = new ConfigBool(label, show);
    box->SetTitle({});
    box->setToolTip(help);
    boxes_grid->addWidget(box, row, 0);
    return row;
  };
  const auto add_shape_row = [this, boxes_grid, add_check_row](const QString& label,
                                                               const Config::Info<bool>& show,
                                                               const Config::Info<int>& opacity,
                                                               const QString& help) {
    const int row = add_check_row(label, show, help);
    auto* slider = new ConfigSlider(0, 100, opacity);
    slider->setOrientation(Qt::Horizontal);
    auto* value = new QLabel;
    const auto show_value = [value](int percent) {
      value->setText(QStringLiteral("%1%").arg(percent));
    };
    show_value(slider->value());
    connect(slider, &QSlider::valueChanged, this, show_value);
    boxes_grid->addWidget(new QLabel(tr("Opacity")), row, 1);
    boxes_grid->addWidget(slider, row, 2);
    boxes_grid->addWidget(value, row, 3);
  };
  const auto shape_help = [](const QString& what, const QString& hotkey, const QString& where) {
    return QStringLiteral("<p>%1<br>%2</p><p><b><span style=\"background-color:#ffe066; "
                          "color:#000000;\">%3</span></b></p>")
        .arg(what.toHtmlEscaped(), hotkey.toHtmlEscaped(), where.toHtmlEscaped());
  };
  add_shape_row(tr("Show Hitboxes"), Config::NETPLAY_SUBSPACE_SHOW_HITBOXES,
                Config::NETPLAY_SUBSPACE_HITBOX_OPACITY,
                shape_help(tr("Shows moves' hitboxes. Red = attacks/items. Purple = grabs."),
                           tr("Hotkey: Ctrl+H."),
                           tr("Hitboxes will show in every mode offline/in replays, but online "
                              "they will only show in Training Mode.")));
  add_check_row(tr("Show Hitbox Angles"), Config::NETPLAY_SUBSPACE_SHOW_HITBOX_ANGLES,
                shape_help(tr("Shows hitboxes' launch angles. Requires \"Show Hitboxes\" to be "
                              "on."),
                           tr("Hotkey: Ctrl+Shift+H."),
                           tr("Angles will show in every mode offline/in replays, but online "
                              "they will only show in Training Mode.")));
  add_shape_row(tr("Show Hurtboxes"), Config::NETPLAY_SUBSPACE_SHOW_HURTBOXES,
                Config::NETPLAY_SUBSPACE_HURTBOX_OPACITY,
                shape_help(tr("Shows characters' hurtboxes. Yellow = vulnerable. Blue = "
                              "intangible. Green = invincible."),
                           tr("Hotkey: Ctrl+J."),
                           tr("Hurtboxes will show in every mode offline/in replays, but online "
                              "they will only show in Training Mode.")));
  add_shape_row(tr("Show ECB"), Config::NETPLAY_SUBSPACE_SHOW_ECB,
                Config::NETPLAY_SUBSPACE_ECB_OPACITY,
                shape_help(tr("Shows characters' Environmental Collision Box (ECB)."),
                           tr("Hotkey: Ctrl+K."),
                           tr("The ECB will show in every mode offline/in replays, but online it "
                              "will only show in Training Mode.")));
  boxes_grid->setColumnStretch(2, 1);

  auto* main_layout = new QVBoxLayout;
  main_layout->addWidget(netplay_box);
  main_layout->addWidget(corner_box);
  main_layout->addWidget(ping_box);
  main_layout->addWidget(boxes_box);
  main_layout->addWidget(link_box);
  main_layout->addStretch();
  setLayout(main_layout);
}
