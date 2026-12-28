// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <functional>
#include <map>
#include <memory>
#include <string>
#include <utility>

#include <QList>
#include <QHash>
#include <QObject>
#include <QPointer>
#include <QSet>
#include <QString>
#include <QStringList>

class ChatModel;
class FriendChatDialog;
class FriendsListDialog;
class InvitePopup;
class NetPlaySetupDialog;
class QCheckBox;
class QDialog;
class QLineEdit;
class QThreadPool;
class QTimer;
class QWidget;
class SignInDialog;

namespace Orca::Account
{
class Client;
}

// One friend as the server tells it. `state`: "offline", "idle", "room" or "match".
struct AccountFriend
{
  QString name;
  QString state;
  QString watch_id;
  // As Orca::Account::Online says.
  bool online = false;
  // The friend's avatar: the number of a picture (AvatarArt draws it); 0 when the server says none.
  int avatar = 0;

  bool Online() const { return online; }
};

// The launcher's account: who is signed in, the friends list, invitations. It is the only place
// of the windows that talks to Core/Orca/Account (the server calls and the live connection), and
// what the existing windows call from their few marked lines ("[accounts W3]").
//
// All of it lives on the main thread, except the two static functions named below. Server calls
// run on one worker thread, one after the other; their answers come back as signals.
class AccountHooks final : public QObject
{
  Q_OBJECT

public:
  static AccountHooks* Instance();
  ~AccountHooks() override;

  enum class Server
  {
    Unknown,  // not asked yet, or no answer
    Old,      // answers, but has no accounts
    Unsafe,   // not https and not this PC: no account call is made to it
    Ready,
  };

  Server ServerState() const { return m_server; }
  bool Available() const { return m_server == Server::Ready; }
  // Signed in to a registered account (there is a token).
  bool SignedIn() const { return Available() && !m_token.empty(); }
  // The account's name, or the name a guest plays under; empty for none.
  QString Name() const { return m_name; }
  // The name this player plays under, never empty: Name(), else the name the settings hold.
  // With Anyone and With Friends read it; they have no name box of their own (owner's rule).
  QString PlayName() const;
  // A name was chosen: signed in, or typed once. False again after a sign-out.
  static bool HasName();
  // Runs `then` when a name was chosen. Without one the Profile window asks for it first; `then`
  // runs after its OK, and not at all when it is closed, or when `asker` is gone.
  void AskName(QWidget* asker, std::function<void()> then);
  // For the home screen's button: the name, with " (guest)" behind one that has no password;
  // "Choose name" without one.
  QString NameShown() const;
  // Why the friends cannot be shown; empty when they can.
  QString WhyNoFriends() const;

  // ---- For the match search's own thread (MatchDialog::Search); safe from any thread.
  // The token to put into the queue message for this server; empty for none.
  static std::string TokenFor(const std::string& site);
  // Whether the ranked key is still sent to this server: yes unless it is known to have accounts.
  static bool SendKey(const std::string& site);
  // Whether this server has answered the question "do you have accounts" (review C6): a search
  // waits a moment for that, so a kept sign-in is sent with it.
  static bool ServerKnown(const std::string& site);
  // The server refused a ranked search that came without the ranked key (review C3): it has no
  // accounts after all. The key is sent again from now, and the server is asked anew.
  static void ServerDoubted(const std::string& site);
  // Asks the server now whether it has accounts, unless that is being asked. Main thread.
  void CheckSoon();

  // ---- Account. The answer is EnterDone.
  void Enter(const QString& name, const QString& password);
  void Register(const QString& name, const QString& password);
  void SignOut();
  // A name that can be registered (the server decides in the end).
  static bool ValidName(const QString& name);
  // A name as the server gave it, to show and to ask the server about: whole, whatever letters and
  // signs it has. It is plain text: where a text may be read as HTML, escape it.
  static QString Shown(const QString& name);
  // The first `most` characters. An emoji is one character, and is never cut in half.
  static QString FirstCharacters(const QString& text, int most);

  // ---- The avatar (the owner, 2026-12-25).
  // This player's own: the account's as the server keeps it, when signed in to a server that
  // keeps avatars; otherwise the one chosen on this PC (a guest's, and a registered player's on a
  // server of before avatars). Never a number that is no avatar.
  int Avatar() const;
  // The avatar window's choice. Signed in: asked of the server, shown at once. A guest: kept on
  // this PC. Changed() tells the windows.
  void SetAvatar(int number);
  // The avatar of somebody who asked to be this player's friend, or was asked: 0 when the server
  // gave none.
  int RequestAvatar(const QString& name) const;

  // ---- Friends.
  const QList<AccountFriend>& Friends() const { return m_friends; }
  const QStringList& RequestsIn() const { return m_requests_in; }
  const QStringList& RequestsOut() const { return m_requests_out; }
  // The seconds until the Refresh button may be pressed again; 0 when it may.
  int RefreshWait() const;
  // The Refresh button. Does nothing while RefreshWait() is not 0.
  void RefreshByUser();
  // The list is asked again soon, at most once in ten seconds.
  // With `every_ms` above ten seconds: only if the list was not asked for that long (for a
  // caller that repeats by itself).
  void RefreshQuietly(qint64 every_ms = 0);
  // `what`: "add", "accept", "decline", "remove". The answer is SocialDone.
  void Social(const QString& what, const QString& name);
  // Account names on the server that contain `text`. The answer is SearchDone.
  void Search(const QString& text);
  // The Spectate list's ids of the games friends are in.
  QSet<QString> FriendWatchIds() const { return m_watch_ids; }

  // ---- Invitations.
  // Invites the friends, in this order: the first INVITE_MOST to play, the others to watch (into
  // a full room everybody to watch); into the room this launcher is in, or into a new one that
  // is hosted when the first of them accepts. What happens is told by InviteNote.
  void Invite(const QStringList& names, QWidget* asker);
  // Why nobody can be invited from here right now, as a sentence; empty when Invite would go on
  // to ask the server. Invite itself begins with it. It asks nothing of the server and nothing of
  // the With Friends window (whether a game is chosen there is found by Invite alone).
  QString WhyNoInvite() const;
  // The invited player's answer (InvitePopup).
  void Answer(const QString& id, bool accept);
  bool InRoom() const;

  // ---- Chat with a friend (the owner, 2026-12-25). The lines live in this object, never in a
  // file: they are gone when the app closes, when the player signs out or enters another name,
  // and when the match server changes. A friend who has another name now is another chat; the old
  // one can be read and is closed.
  // Opens the friend's chat window; an open one comes forward.
  void ShowChat(const QString& name);
  // Sends a line. False with `problem` when it is not taken; the text stays in the box then.
  bool SendChat(const QString& name, const QString& text, QString* problem);
  // Why nothing can be written to this friend now, as a sentence; empty when something can. That
  // the friend is offline or in a game is no such reason: a red line says it after the try.
  QString WhyNoChat(const QString& name) const;
  int ChatUnread(const QString& name) const;
  // A game of any kind runs here: also a replay or a watched game. Friends' lines wait for its
  // end, and nothing of the chat comes forward.
  bool GameRunning() const;

  // ---- What the existing windows call.
  // With Friends' setup window: it hosts and joins for an invitation.
  void SetSetupDialog(NetPlaySetupDialog* dialog);
  // A game began or ended here. `room`: With Anyone's room at the match server, if any.
  void SetPlaying(bool playing, const std::string& room = std::string());
  // The one "Disallow Spectators" box. Every box made here shows the same setting.
  QCheckBox* NewDisallowBox(bool with_friends, QWidget* parent = nullptr);
  void ShowFriendsList(QWidget* parent);
  // The window with the name field. 	o_register: it gives the name a password; else it changes
  // the name (and signs in when the name has a password).
  void ShowSignIn(QWidget* parent, bool to_register = false);
  // The small window behind the home screen's name button: Change name, Register, Sign out.
  void ShowAccountWindow(QWidget* parent);
  // The room window's "Invite friends...": the list of Online Now in a window of its own.
  void ShowInviteWindow(QWidget* parent);
  // The home screen's name button (bottom left), once the main window stands.
  void PlaceBadge(QWidget* main_window);

signals:
  // The server's state, the name or the sign-in changed.
  void Changed();
  void FriendsChanged();
  void FriendWatchIdsChanged(const QSet<QString>& ids);
  // The answer to Enter, Register and SignOut. `error` is a sentence for the player.
  // `has_password`: refused because the name is registered and its password was missing or wrong.
  void EnterDone(bool ok, const QString& error, bool has_password = false, bool taken = false);
  void SocialDone(const QString& what, const QString& name, bool ok, const QString& error);
  void SearchDone(const QString& text, const QStringList& names, bool more, const QString& error);
  // A line about the friends list or an invitation, for the windows that show the list.
  void InviteNote(const QString& text);
  void DisallowChanged(bool on);
  // The unread messages of a chat changed, or the chats are gone.
  void ChatsChanged();
  // The live connection, which the chat goes over, came or went.
  void ChatLinkChanged();

private:
  AccountHooks();

  struct Live;

  static std::string Site();
  void Poll();
  void CheckServer();
  void ServerChecked(const std::string& site, Server state,
                     std::shared_ptr<Orca::Account::Client> client);
  void Share();
  void StartLive();
  void StopLive();
  void SessionEnded(const QString& why);
  void DoEnter(const QString& name, const QString& password, bool to_register);
  void FetchFriends();
  void TellState(bool force);
  // The players of the room this launcher is in; `invited`: the friends being invited now, who
  // are not counted.
  int PlayersInRoom(const QStringList& invited) const;
  QString RoomCode() const;
  void Invited(const QString& id, const QString& from, bool watch, int seconds);
  void InviteResult(const QString& id, const QString& to, const QString& word);
  void Join(const QString& id, const QString& code, bool watch);
  void Accepted(const QString& id);
  void SendCodes();
  struct Chat
  {
    QString name;
    ChatModel* model = nullptr;
    QPointer<FriendChatDialog> window;
  };
  // A friend's line that waits: for the end of a game here, or for the friends list.
  struct ChatLineIn
  {
    QString from;
    QString text;
    qint64 at_ms = 0;
  };
  static QString ChatKey(const QString& name);
  bool IsFriend(const QString& name) const;
  Chat& ChatOf(const QString& name);
  void ChatArrived(const QString& from, const QString& text);
  // Adds the line to its chat. False: the sender is not on the list (the line waits for it).
  bool ChatDeliver(const ChatLineIn& line);
  void ChatPark(const ChatLineIn& line);
  void ChatFlash();
  void ChatResult(quint32 number, const QString& word);
  void ChatNotSent();
  void ChatTick();
  void ChatListCame(qint64 asked_ms);
  void ClearChats();

  void Tell(const QString& text);
  // " Still waiting for: A, B." for the friends who were invited and have not answered; empty
  // when there is none.
  QString StillAsked() const;
  // "Asked to play: A, B, C. Asked to watch: D. Waiting for the answer..." for the friends who
  // have not answered yet ("Asked: A. ..." when nobody was asked to watch).
  QString AskedLine() const;
  QWidget* Asker() const;
  // The window with the name field, made at its first use.
  SignInDialog* SignInWindow(QWidget* parent);

  QThreadPool* m_pool;
  QTimer* m_poll;
  QTimer* m_code_timer;
  // This server's client (Core/Orca/Account): made when the server is asked, shared with the
  // calls that still run on the worker thread.
  std::shared_ptr<Orca::Account::Client> m_client;
  std::unique_ptr<Live> m_live;

  Server m_server = Server::Unknown;
  // The match server all of this is about, and when it was last asked whether it has accounts.
  std::string m_site;
  qint64 m_checked_ms = 0;
  bool m_checking = false;
  QString m_name;
  std::string m_token;
  // Counts the names that came from the sign-in window: name fields take each one once.
  int m_name_serial = 0;

  QList<AccountFriend> m_friends;
  QStringList m_requests_in;
  QStringList m_requests_out;
  // The avatars of the names in the two lists above, by name as shown.
  QHash<QString, int> m_request_avatars;
  // The signed-in account's avatar as the server said it; -1: it never said one.
  int m_account_avatar = -1;
  // SetAvatar calls on their way: the friends list's word of the avatar is older than they are.
  int m_avatar_calls = 0;
  QSet<QString> m_watch_ids;
  bool m_fetching = false;
  bool m_fetch_again = false;
  qint64 m_fetched_ms = 0;
  QTimer* m_fetch_timer;

  // What the server was last told of this launcher.
  QString m_state_told;
  qint64 m_state_told_ms = 0;
  bool m_playing = false;
  std::string m_play_room;
  // The code of the room this launcher is in, when it is not the host. Never logged.
  QString m_room_code;
  bool m_was_in_room = false;

  // The invitations sent from here whose friend accepted and that wait for the room's code, and
  // when that wait began.
  QSet<QString> m_code_wanted;
  qint64 m_code_wanted_ms = 0;
  // The one invitation this player accepted and whose code may be used.
  QString m_accepted_id;
  // The friends invited from here who have not answered yet, in the order they were invited
  // (the note line names them all), and when the last of them was invited.
  QStringList m_invited;
  qint64 m_invited_ms = 0;
  // Those of m_invited who were asked to watch.
  QStringList m_invited_watch;

  // The chats, by ChatKey.
  std::map<QString, Chat> m_chats;
  // Lines sent from here that the server has not answered: number to chat and time.
  std::map<quint32, std::pair<QString, qint64>> m_chat_sent;
  quint32 m_chat_number = 0;
  QList<ChatLineIn> m_chat_held;
  QList<ChatLineIn> m_chat_parked;
  QTimer* m_chat_timer;
  // Whether the server was told that a game program runs that is no match.
  bool m_game_told = false;
  // Whether it was told that no more chat lines can wait here.
  bool m_full_told = false;
  QPointer<QWidget> m_main;

  QPointer<NetPlaySetupDialog> m_setup;
  QPointer<QWidget> m_asker;
  QPointer<InvitePopup> m_popup;
  QPointer<FriendsListDialog> m_friends_window;
  QPointer<SignInDialog> m_sign_in;
  // What waits for a name (AskName), and for whom.
  std::function<void()> m_after_name;
  QPointer<QWidget> m_after_name_asker;
  QPointer<QDialog> m_invite_window;
  QPointer<QDialog> m_account_window;
};
