// Copyright 2016 Dolphin Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include "DolphinQt/AboutDialog.h"

#include <QLabel>
#include <QTextEdit>
#include <QVBoxLayout>
#include <QtGlobal>
#ifdef HAVE_SDL3
#include <SDL3/SDL_version.h>
#endif

#include "Common/Version.h"

#include "DolphinQt/Resources.h"

AboutDialog::AboutDialog(QWidget* parent) : QDialog(parent)
{
  setWindowTitle(tr("About Subspace"));

  QString branch_str = QString::fromStdString(Common::GetScmBranchStr());
  const int commits_ahead = Common::GetScmCommitsAheadMaster();
  if (commits_ahead > 0)
  {
    branch_str = tr("%1 (%2)").arg(
        branch_str,
        // i18n: A positive number of version control commits made compared to some named branch
        tr("%1 commit(s) ahead of %2").arg(commits_ahead).arg(QStringLiteral("master")));
  }

#ifdef HAVE_SDL3
  const int sdl_version = SDL_GetVersion();
  QString sdl_str = QString::fromStdString("%1.%2.%3")
                        .arg(SDL_VERSIONNUM_MAJOR(sdl_version))
                        .arg(SDL_VERSIONNUM_MINOR(sdl_version))
                        .arg(SDL_VERSIONNUM_MICRO(sdl_version));
#endif

  // The build calls itself "Subspace-1.2.0"; the name is already above it.
  QString version = QString::fromStdString(Common::GetScmDescStr());
  const QString name = QStringLiteral("Subspace-");
  if (version.startsWith(name))
    version.remove(0, name.size());

  const QString text =
      QStringLiteral(R"(
<p style='font-size:38pt; font-weight:400;'>Subspace</p>

<p style='font-size:18pt;'>%VERSION_STRING%</p>

<p style='font-size: small;'>
%BRANCH%<br>
%REVISION%<br><br>
%QT_VERSION%<br>
%SDL_VERSION%
</p>

<p>
%ABOUT_DOLPHIN%
</p>

<p>
%GAMES_YOU_OWN%
</p>

<p>
Dolphin: <a href='https://github.com/dolphin-emu/dolphin/blob/master/COPYING'>%LICENSE%</a> |
<a href='https://github.com/dolphin-emu/dolphin/graphs/contributors'>%AUTHORS%</a>
</p>
)")
          .replace(QStringLiteral("%VERSION_STRING%"),
                   tr("Version %1").arg(version))
          .replace(QStringLiteral("%BRANCH%"),
                   // i18n: "Branch" means the version control term, not a literal tree branch.
                   tr("Branch: %1").arg(branch_str))
          .replace(QStringLiteral("%REVISION%"),
                   tr("Revision: %1").arg(QString::fromUtf8(Common::GetScmRevGitStr().c_str())))
          .replace(QStringLiteral("%QT_VERSION%"),
                   tr("Using Qt %1").arg(QStringLiteral(QT_VERSION_STR)))
#ifdef HAVE_SDL3
          .replace(QStringLiteral("%SDL_VERSION%"), tr("Using SDL %1").arg(sdl_str))
#else
          .replace(QStringLiteral("%SDL_VERSION%"), tr("SDL disabled"))
#endif
          .replace(QStringLiteral("%ABOUT_DOLPHIN%"),
                   tr("Subspace is a rollback netcode core for online play of Super Smash Bros. "
                      "Brawl. It is a fork of the Dolphin emulator (Dolphin x64 ver 2609) using "
                      "Orca netcode"))
          .replace(QStringLiteral("%GAMES_YOU_OWN%"),
                   tr("This software should not be used to play games you do not legally own."))
          .replace(QStringLiteral("%LICENSE%"), tr("License"))
          .replace(QStringLiteral("%AUTHORS%"), tr("Authors"));

  QLabel* text_label = new QLabel(text);
  text_label->setTextInteractionFlags(Qt::TextBrowserInteraction);
  text_label->setOpenExternalLinks(true);
  text_label->setWordWrap(true);
  text_label->setMinimumWidth(460);

  QLabel* copyright = new QLabel(
      QStringLiteral("<small>%1</small>")
          .arg(
              // i18n: This message uses curly quotes in English. If you want to use curly quotes
              // in your translation, please use the type of curly quotes that's appropriate for
              // your language. If you aren't sure which type is appropriate, see
              // https://en.wikipedia.org/wiki/Quotation_mark#Specific_language_features
              tr("\u00A9 2003-2024+ Dolphin Team.<br>\u00A9 2026+ AM.<br>"
                 "\u00A9 2026+ Subspace Project.<br>"
                 "\u201cGameCube\u201d and \u201cWii\u201d are trademarks of Nintendo. "
                 "Subspace is not affiliated with Nintendo in any way.")));

  QLabel* logo = new QLabel();
  logo->setPixmap(Resources::GetMisc(Resources::MiscID::Logo).pixmap(200, 200));
  logo->setContentsMargins(30, 0, 30, 0);

  QVBoxLayout* main_layout = new QVBoxLayout;
  QHBoxLayout* h_layout = new QHBoxLayout;

  setLayout(main_layout);
  main_layout->setSizeConstraint(QLayout::SetFixedSize);
  main_layout->addLayout(h_layout);
  main_layout->addWidget(copyright);
  copyright->setAlignment(Qt::AlignCenter);
  copyright->setContentsMargins(0, 15, 0, 0);

  h_layout->setAlignment(Qt::AlignLeft);
  h_layout->addWidget(logo);
  h_layout->addWidget(text_label);
}
