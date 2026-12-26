// Copyright 2026 Subspace
// SPDX-License-Identifier: GPL-2.0-or-later

#include <array>
#include <cstddef>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "Common/CommonPaths.h"
#include "Common/CommonTypes.h"
#include "Common/FileUtil.h"
#include "Core/Orca/Account/Account.h"
#include "Core/Orca/Account/SessionStore.h"
#include "Core/Orca/Account/Social.h"

// Accounts and friends as Orca::Account has them, without a window and without a network: the
// name rules, the Refresh button's wait, every request against a made-up server (what leaves, and
// that a password or a token never leaves in an address), the kept session, the lists the windows
// show, and the live connection's messages. Every name here is made up.
namespace
{
using namespace Orca::Account;

const std::string SITE = "https://match.example";
const std::string TOKEN = "test-token_0123456789abcdefghijklmnopqrstuv";
const std::string OTHER_TOKEN = "other-token_0123456789abcdefghijklmnopqrst";
const std::string PASSWORD = "correct horse";

std::string PathOf(const std::string& url)
{
  return url.starts_with(SITE) ? url.substr(SITE.size()) : url;
}

// The match server, made up: it notes every request and answers what the test told it to.
class FakeServer
{
public:
  // false: an older server, whose status says nothing of accounts.
  bool accounts = true;
  // false: no answer to anything.
  bool up = true;
  std::vector<Request> seen;

  void Answer(const std::string& path, int status, const std::string& body)
  {
    m_answers[path] = Reply{status, body};
  }

  Transport Wire()
  {
    return [this](const Request& request) -> Reply {
      seen.push_back(request);
      Reply reply;
      if (!up)
        return reply;
      const std::string path = PathOf(request.url);
      if (path == "/v1/status")
      {
        reply.status = 200;
        reply.body = accounts ? R"({"waiting":0,"accounts":1})" : R"({"waiting":0})";
        return reply;
      }
      const auto it = m_answers.find(path);
      if (it != m_answers.end())
        return it->second;
      reply.status = 404;
      reply.body = "{}";
      return reply;
    };
  }

  size_t Count(const std::string& path) const
  {
    size_t count = 0;
    for (const Request& request : seen)
      count += PathOf(request.url) == path ? 1 : 0;
    return count;
  }

  // The last request to `path`; an empty one (and a failed check) when there was none.
  Request Last(const std::string& path) const
  {
    for (auto it = seen.rbegin(); it != seen.rend(); ++it)
    {
      if (PathOf(it->url) == path)
        return *it;
    }
    ADD_FAILURE() << "no request to " << path;
    return {};
  }

private:
  std::map<std::string, Reply> m_answers;
};

std::string SignedInAnswer(const std::string& name, const std::string& token)
{
  return R"({"name":")" + name + R"(","registered":true,"token":")" + token + R"("})";
}

void SignIn(FakeServer* server, Client* client)
{
  server->Answer("/v1/account/enter", 200, SignedInAnswer("Ava", TOKEN));
  const Result result = client->Enter("Ava", PASSWORD);
  ASSERT_TRUE(result.ok) << result.code << " " << result.error;
  ASSERT_TRUE(client->SignedIn());
}

// Nothing that left carried `secret` in its address.
void ExpectNeverInAnAddress(const FakeServer& server, const std::string& secret)
{
  for (const Request& request : server.seen)
    EXPECT_EQ(request.url.find(secret), std::string::npos) << request.url;
}

std::vector<std::string> NamesOf(const std::vector<Friend>& friends)
{
  std::vector<std::string> names;
  for (const Friend& one : friends)
    names.push_back(one.name);
  return names;
}

// The user folder for one test, as LocalStoreTest has it.
class UserFolder
{
public:
  UserFolder() : m_old(File::GetUserPath(D_USER_IDX)), m_dir(File::CreateTempDir())
  {
    File::SetUserPath(D_USER_IDX, m_dir + DIR_SEP);
    File::CreateFullPath(File::GetUserPath(D_CONFIG_IDX));
  }
  ~UserFolder()
  {
    File::SetUserPath(D_USER_IDX, m_old);
    File::DeleteDirRecursively(m_dir);
  }

private:
  std::string m_old;
  std::string m_dir;
};
}  // namespace

// ---- Names ----

TEST(OrcaAccountNames, TheKeyIsLowerCaseLettersAndDigits)
{
  EXPECT_EQ(IdKey("Ava"), "ava");
  EXPECT_EQ(IdKey("Ava Ben_9.x-Y"), "avaben9xy");
  EXPECT_EQ(IdKey("A v a"), IdKey("ava"));
  EXPECT_EQ(IdKey(""), "");
  EXPECT_EQ(IdKey(" _-."), "");
  // A name with a letter that is not ASCII has no key at all (the server's rule, review C1):
  // it is never taken for the ASCII letters it also holds.
  EXPECT_EQ(IdKey("Av\xC3\xA9"), "");
  EXPECT_EQ(IdKey("\xC3\x9Cnal"), "");
}

// The owner, 2026-12-24: look-alike names are allowed. Upper and lower case are one name.
TEST(OrcaAccountNames, LookAlikesHaveKeysOfTheirOwn)
{
  EXPECT_EQ(IdKey("BOB"), IdKey("bob"));
  EXPECT_EQ(IdKey("B.o-b"), IdKey("Bob"));
  EXPECT_NE(IdKey("B0b"), IdKey("Bob"));
  EXPECT_NE(IdKey("Dani1"), IdKey("Danil"));
  EXPECT_NE(IdKey("Morn"), IdKey("Mom"));
  EXPECT_NE(IdKey("5tar"), IdKey("Star"));
}

TEST(OrcaAccountNames, ANameThatCanBeRegistered)
{
  for (const char* name : {"Av", "Ava", "ava ben", "Ava_Ben-9.x", "9lives", "A2345678901234567890"})
    EXPECT_TRUE(ValidName(name)) << name;
  for (const char* name :
       {"", "A", "A23456789012345678901", " Ava", "Ava ", "_Ava", "Ava.", "Av!", "Ava\tBen",
        "Av\xC3\xA9", "A_", "-", ".."})
  {
    EXPECT_FALSE(ValidName(name)) << name;
  }
  // Signs between two letters are fine: the key is still two characters.
  EXPECT_TRUE(ValidName("a-.b"));
  EXPECT_TRUE(ValidName("a1"));
}

TEST(OrcaAccountNames, ReservedWordsCannotBeRegistered)
{
  for (const char* name : {"admin", "Admin", "ad min", "Mod", "moderator", "server", "System",
                           "Subspace", "guest", "Player", "p.l-a_y e r"})
  {
    EXPECT_FALSE(ValidName(name)) << name;
  }
  // The same word in other case or with signs in it is still the word.
  EXPECT_FALSE(ValidName("Adm In"));
  // A name that only looks like one of them is allowed (look-alike names are allowed).
  for (const char* name : {"adm1n", "5erver", "sy5tem", "p1ayer", "rnod", "gue5t", "5ub5pace",
                           "M0derat0r"})
  {
    EXPECT_TRUE(ValidName(name)) << name;
  }
  for (const char* name : {"Admin2", "Players", "Modest", "Guesto", "Mode", "Serve"})
    EXPECT_TRUE(ValidName(name)) << name;
}

TEST(OrcaAccountNames, AGuestNameKeepsTodaysRule)
{
  EXPECT_TRUE(ValidGuestName("A"));
  EXPECT_TRUE(ValidGuestName("Ava!"));
  EXPECT_TRUE(ValidGuestName(std::string(24, 'a')));
  EXPECT_FALSE(ValidGuestName(std::string(25, 'a')));
  // Characters are counted, not bytes: 24 letters of two bytes each.
  std::string wide;
  for (int i = 0; i < 24; ++i)
    wide += "\xC3\xA9";
  EXPECT_TRUE(ValidGuestName(wide));
  EXPECT_FALSE(ValidGuestName(wide + "\xC3\xA9"));
  EXPECT_FALSE(ValidGuestName(""));
  EXPECT_FALSE(ValidGuestName("Ava\nBen"));
  EXPECT_FALSE(ValidGuestName(std::string("Ava\x7F")));
  // Half a character, and a too long form of "/".
  EXPECT_FALSE(ValidGuestName("Ava\xC3"));
  EXPECT_FALSE(ValidGuestName("Ava\xC0\xAF"));
}

// The owner, 2026-12-25: 20 letters for guests and registered names. A name of 21 to 24 that
// exists already keeps working (ValidGuestName above); only choosing a new one is refused.
TEST(OrcaAccountNames, ANewGuestNameHasTwentyAtMost)
{
  EXPECT_TRUE(ValidNewGuestName("A"));
  EXPECT_TRUE(ValidNewGuestName(std::string(20, 'a')));
  EXPECT_FALSE(ValidNewGuestName(std::string(21, 'a')));
  EXPECT_FALSE(ValidNewGuestName(std::string(24, 'a')));
  // Characters are counted, not bytes.
  std::string wide;
  for (int i = 0; i < 20; ++i)
    wide += "\xC3\xA9";
  EXPECT_TRUE(ValidNewGuestName(wide));
  EXPECT_FALSE(ValidNewGuestName(wide + "\xC3\xA9"));
  EXPECT_FALSE(ValidNewGuestName(""));
  EXPECT_FALSE(ValidNewGuestName("Ava\nBen"));
  // A registered name: 20 as before.
  EXPECT_TRUE(ValidName(std::string(20, 'a')));
  EXPECT_FALSE(ValidName(std::string(21, 'a')));
  // The old ones still count as names that exist.
  EXPECT_TRUE(ValidGuestName(std::string(21, 'a')));
  EXPECT_TRUE(ValidGuestName(std::string(24, 'a')));
}

TEST(OrcaAccountNames, PasswordsAndTokens)
{
  EXPECT_FALSE(ValidPassword(""));
  EXPECT_FALSE(ValidPassword(std::string(4, 'p')));
  // The owner, 2026-12-24: 5 or more characters is the only rule (one letter five times is fine).
  EXPECT_TRUE(ValidPassword(std::string(5, 'p')));
  EXPECT_TRUE(ValidPassword("12345"));
  EXPECT_TRUE(ValidPassword(std::string(8, 'p')));
  EXPECT_TRUE(ValidPassword(std::string(128, 'p')));
  EXPECT_FALSE(ValidPassword(std::string(129, 'p')));
  EXPECT_TRUE(ValidPassword("pass word with spaces"));
  EXPECT_FALSE(ValidPassword("half a letter \xC3"));

  EXPECT_TRUE(ValidToken(TOKEN));
  EXPECT_TRUE(ValidToken(std::string(20, 'k')));
  EXPECT_TRUE(ValidToken(std::string(128, 'k')));
  EXPECT_FALSE(ValidToken(std::string(19, 'k')));
  EXPECT_FALSE(ValidToken(""));
  EXPECT_FALSE(ValidToken(std::string(129, 'k')));
  EXPECT_FALSE(ValidToken(TOKEN + " "));
  EXPECT_FALSE(ValidToken("token/with+other=characters"));
}

TEST(OrcaAccountNames, AccountRequestsGoOnlyToASecureSite)
{
  for (const char* site : {"https://match.example", "https://match.example:8443",
                           "https://[2001:db8::1]", "https://[2001:db8::1]:8443",
                           "http://127.0.0.1", "http://127.0.0.1:8765"})
  {
    EXPECT_TRUE(SafeSite(site)) << site;
  }
  for (const char* site :
       {"", "match.example", "http://match.example", "http://match.example:8765",
        "http://localhost:8765", "http://127.0.0.1.match.example", "http://127.0.0.1:",
        "http://127.0.0.1:99999999", "https://", "https://:8443", "https://match.example/",
        "https://match.example/v1", "https://user@match.example", "https://match.example?x=1",
        "https://match.example#x", "https://match example", "https://match.example:port",
        "ftp://match.example", "HTTPS://match.example", "wss://match.example",
        "https://match.example\\x", "https://match%2eexample"})
  {
    EXPECT_FALSE(SafeSite(site)) << site;
  }
  EXPECT_FALSE(SafeSite("https://" + std::string(300, 'a')));
}

TEST(OrcaAccountNames, TheOriginATokenIsBoundTo)
{
  EXPECT_EQ(Origin("https://match.example"), "https://match.example");
  EXPECT_EQ(Origin("https://MATCH.Example"), "https://match.example");
  EXPECT_EQ(Origin("https://match.example:443"), "https://match.example");
  EXPECT_EQ(Origin("https://match.example:8443"), "https://match.example:8443");
  EXPECT_EQ(Origin("http://127.0.0.1:80"), "http://127.0.0.1");
  EXPECT_EQ(Origin("http://127.0.0.1:8765"), "http://127.0.0.1:8765");
  EXPECT_NE(Origin("https://match.example"), Origin("https://match.example:8443"));
}

// ---- The Refresh button ----

TEST(OrcaAccountRefresh, OneRefreshEveryTenSeconds)
{
  RefreshGate gate;
  EXPECT_EQ(gate.WaitSeconds(0), 0);
  EXPECT_EQ(gate.WaitSeconds(123456), 0);
  gate.Used(1000);
  EXPECT_EQ(gate.WaitSeconds(1000), 10);
  EXPECT_EQ(gate.WaitSeconds(1001), 10);
  EXPECT_EQ(gate.WaitSeconds(2000), 9);
  EXPECT_EQ(gate.WaitSeconds(10001), 1);
  EXPECT_EQ(gate.WaitSeconds(10999), 1);
  EXPECT_EQ(gate.WaitSeconds(11000), 0);
  EXPECT_EQ(gate.WaitSeconds(500000), 0);
}

TEST(OrcaAccountRefresh, TheFifthRefreshInsideAMinuteWaitsAMinute)
{
  RefreshGate gate;
  for (const s64 time : {0, 10000, 20000, 30000})
  {
    EXPECT_EQ(gate.WaitSeconds(time), 0) << time;
    gate.Used(time);
    EXPECT_EQ(gate.WaitSeconds(time), 10) << time;
  }
  gate.Used(40000);
  EXPECT_EQ(gate.WaitSeconds(40000), 60);
  EXPECT_EQ(gate.WaitSeconds(70000), 30);
  EXPECT_EQ(gate.WaitSeconds(99999), 1);
  EXPECT_EQ(gate.WaitSeconds(100000), 0);
  // After the long wait the next refresh is an ordinary one again.
  gate.Used(100000);
  EXPECT_EQ(gate.WaitSeconds(100000), 10);
}

TEST(OrcaAccountRefresh, FiveRefreshesSpreadOverAMinuteOrMoreStayAtTen)
{
  RefreshGate slow;
  for (const s64 time : {0, 15000, 30000, 45000, 60000, 75000, 90000})
  {
    slow.Used(time);
    EXPECT_EQ(slow.WaitSeconds(time), 10) << time;
  }
  // One millisecond under a minute from the first to the fifth: the long wait.
  RefreshGate fast;
  for (const s64 time : {0, 14000, 28000, 42000})
    fast.Used(time);
  fast.Used(59999);
  EXPECT_EQ(fast.WaitSeconds(59999), 60);
}

TEST(OrcaAccountRefresh, AClockThatJumpsBackNeverLengthensTheWait)
{
  RefreshGate gate;
  gate.Used(500000);
  EXPECT_EQ(gate.WaitSeconds(0), 10);
  // Times from before the jump do not count towards the five.
  for (const s64 time : {500000, 500001, 500002})
    gate.Used(time);
  gate.Used(1000);
  EXPECT_EQ(gate.WaitSeconds(1000), 10);
}

// ---- Requests: what leaves, and what is made of the answers ----

TEST(OrcaAccountClient, AServerWithAccountsIsToldFromOneWithout)
{
  FakeServer server;
  Client client(SITE, server.Wire());
  EXPECT_TRUE(client.Supported().ok);
  EXPECT_EQ(server.seen.size(), 1u);
  EXPECT_EQ(server.seen[0].method, "GET");
  EXPECT_EQ(server.seen[0].url, SITE + "/v1/status");
  EXPECT_TRUE(server.seen[0].bearer.empty());
  EXPECT_TRUE(server.seen[0].body.empty());

  server.accounts = false;
  const Result old = client.Supported();
  EXPECT_FALSE(old.ok);
  EXPECT_EQ(old.code, "unsupported");
  EXPECT_FALSE(old.error.empty());

  server.up = false;
  const Result away = client.Supported();
  EXPECT_FALSE(away.ok);
  EXPECT_EQ(away.status, 0);
  EXPECT_EQ(away.code, "no-answer");
}

TEST(OrcaAccountClient, AnOlderServerIsSentNoPasswordAndNoToken)
{
  FakeServer server;
  Client client(SITE, server.Wire());
  SignIn(&server, &client);
  server.seen.clear();

  // The same address now answers as an older server does.
  FakeServer old;
  old.accounts = false;
  Client fresh(SITE, old.Wire());
  const Result entered = fresh.Enter("Ava", PASSWORD);
  EXPECT_FALSE(entered.ok);
  EXPECT_EQ(entered.code, "unsupported");
  const Result registered = fresh.Register("Ava", PASSWORD);
  EXPECT_EQ(registered.code, "unsupported");
  std::vector<Friend> friends;
  EXPECT_EQ(fresh.Friends(&friends, nullptr, nullptr).code, "unsupported");
  ASSERT_FALSE(old.seen.empty());
  for (const Request& request : old.seen)
  {
    EXPECT_EQ(PathOf(request.url), "/v1/status");
    EXPECT_TRUE(request.bearer.empty());
    EXPECT_EQ(request.body.find(PASSWORD), std::string::npos);
  }
  // And it is not asked at every call.
  EXPECT_EQ(old.Count("/v1/status"), 1u);
}

TEST(OrcaAccountClient, NothingIsSentToASiteThatIsNotSecure)
{
  FakeServer server;
  Client client("http://match.example", server.Wire());
  for (const Result& result :
       {client.Supported(), client.Enter("Ava", PASSWORD), client.Register("Ava", PASSWORD),
        client.Enter("Ava", ""), client.Add("Ben"), client.Friends(nullptr, nullptr, nullptr)})
  {
    EXPECT_FALSE(result.ok);
    EXPECT_EQ(result.code, "unsafe-site");
    EXPECT_FALSE(result.error.empty());
  }
  EXPECT_TRUE(server.seen.empty());
  EXPECT_FALSE(client.SignedIn());
}

TEST(OrcaAccountClient, AGuestEntersWithANameOnly)
{
  FakeServer server;
  server.Answer("/v1/account/enter", 200, R"({"name":"Ava","registered":false})");
  Client client(SITE, server.Wire());
  const Result result = client.Enter("ava", "");
  EXPECT_TRUE(result.ok);
  EXPECT_EQ(result.status, 200);
  EXPECT_TRUE(result.error.empty());
  // The server's spelling of the name.
  EXPECT_EQ(client.Name(), "Ava");
  EXPECT_FALSE(client.SignedIn());
  EXPECT_TRUE(client.Token().empty());

  const Request sent = server.Last("/v1/account/enter");
  EXPECT_EQ(sent.method, "POST");
  EXPECT_EQ(sent.url, SITE + "/v1/account/enter");
  EXPECT_EQ(sent.body, R"({"name":"ava"})");
  EXPECT_TRUE(sent.bearer.empty());

  // A guest has no friends: nothing is asked of the server.
  const size_t before = server.seen.size();
  const Result friends = client.Friends(nullptr, nullptr, nullptr);
  EXPECT_FALSE(friends.ok);
  EXPECT_EQ(friends.code, "signin");
  EXPECT_EQ(client.Add("Ben").code, "signin");
  bool more = false;
  EXPECT_EQ(client.Search("be", nullptr, &more).code, "signin");
  EXPECT_EQ(server.seen.size(), before);
}

TEST(OrcaAccountClient, AGuestTokenIsNotKept)
{
  // A server that sends a token for a name without a password is not believed.
  FakeServer server;
  server.Answer("/v1/account/enter", 200,
                R"({"name":"Ava","registered":false,"token":")" + TOKEN + R"("})");
  Client client(SITE, server.Wire());
  EXPECT_TRUE(client.Enter("Ava", "").ok);
  EXPECT_FALSE(client.SignedIn());
}

TEST(OrcaAccountClient, SigningInSendsThePasswordInTheBodyOnly)
{
  FakeServer server;
  Client client(SITE, server.Wire());
  SignIn(&server, &client);
  EXPECT_EQ(client.Name(), "Ava");
  EXPECT_EQ(client.Token(), TOKEN);

  const Request sent = server.Last("/v1/account/enter");
  EXPECT_EQ(sent.method, "POST");
  EXPECT_EQ(sent.url, SITE + "/v1/account/enter");
  EXPECT_EQ(sent.body, R"({"name":"Ava","password":"correct horse"})");
  EXPECT_TRUE(sent.bearer.empty());
  ExpectNeverInAnAddress(server, PASSWORD);
  ExpectNeverInAnAddress(server, "correct");
}

TEST(OrcaAccountClient, AWrongPasswordIsToldInTheServersWords)
{
  FakeServer server;
  server.Answer("/v1/account/enter", 401, R"({"error":"Wrong password.","code":"password"})");
  Client client(SITE, server.Wire());
  const Result result = client.Enter("Ava", PASSWORD);
  EXPECT_FALSE(result.ok);
  EXPECT_EQ(result.status, 401);
  EXPECT_EQ(result.code, "password");
  EXPECT_EQ(result.error, "Wrong password.");
  EXPECT_FALSE(client.SignedIn());
  EXPECT_TRUE(client.Name().empty());
}

TEST(OrcaAccountClient, NamesAndPasswordsAreCheckedBeforeAnythingIsSent)
{
  FakeServer server;
  Client client(SITE, server.Wire());
  EXPECT_EQ(client.Register("A", PASSWORD).code, "bad-name");
  EXPECT_EQ(client.Register("admin", PASSWORD).code, "bad-name");
  EXPECT_EQ(client.Register("Ava!", PASSWORD).code, "bad-name");
  EXPECT_EQ(client.Register("Ava", "shrt").code, "bad-password");
  EXPECT_EQ(client.Register("Ava", "").code, "bad-password");
  EXPECT_EQ(client.Enter("", "").code, "bad-name");
  EXPECT_EQ(client.Enter(std::string(25, 'a'), "").code, "bad-name");
  // Entering is choosing a name: 20 at most since 2026-12-25.
  EXPECT_EQ(client.Enter(std::string(21, 'a'), "").code, "bad-name");
  EXPECT_EQ(client.Enter(std::string(24, 'a'), "").code, "bad-name");
  EXPECT_EQ(client.Enter("Ava", "shrt").code, "bad-password");
  EXPECT_EQ(client.Enter("Ava", std::string(129, 'p')).code, "bad-password");
  EXPECT_TRUE(server.seen.empty());
  // An old name outside the rule for registered names can still be played as a guest.
  server.Answer("/v1/account/enter", 200, R"({"name":"Ava!","registered":false})");
  EXPECT_TRUE(client.Enter("Ava!", "").ok);
  EXPECT_EQ(client.Name(), "Ava!");
}

TEST(OrcaAccountClient, RegisteringSecuresTheNameAndSignsIn)
{
  FakeServer server;
  server.Answer("/v1/account/register", 201, R"({"name":"Ava","token":")" + TOKEN + R"("})");
  Client client(SITE, server.Wire());
  const Result result = client.Register("Ava", PASSWORD);
  EXPECT_TRUE(result.ok);
  EXPECT_EQ(result.status, 201);
  EXPECT_TRUE(client.SignedIn());
  EXPECT_EQ(client.Token(), TOKEN);
  const Request sent = server.Last("/v1/account/register");
  EXPECT_EQ(sent.method, "POST");
  EXPECT_EQ(sent.body, R"({"name":"Ava","password":"correct horse"})");
  ExpectNeverInAnAddress(server, PASSWORD);
}

TEST(OrcaAccountClient, ATakenNameAndTheOtherRefusalsOfRegister)
{
  struct Case
  {
    int status;
    const char* body;
    const char* code;
    const char* error;
  };
  for (const Case& c : {Case{409, R"({"error":"Name already registered.","code":"taken"})", "taken",
                             "Name already registered."},
                        Case{409, R"({"error":"Type the name exactly as on the ladder.","code":"exact"})",
                             "exact", "Type the name exactly as on the ladder."},
                        Case{400, R"({"error":"Not a name.","code":"bad-name"})", "bad-name",
                             "Not a name."},
                        Case{429, "", "", "Too many tries. Wait a little and try again."},
                        Case{503, "not json", "", "The server is busy. Try again in a moment."},
                        Case{500, R"({"code":"Not A Word","error":7})", "",
                             "The server answered 500."}})
  {
    FakeServer server;
    server.Answer("/v1/account/register", c.status, c.body);
    Client client(SITE, server.Wire());
    const Result result = client.Register("Ava", PASSWORD);
    EXPECT_FALSE(result.ok) << c.status;
    EXPECT_EQ(result.status, c.status);
    EXPECT_EQ(result.code, c.code) << c.status;
    EXPECT_EQ(result.error, c.error) << c.status;
    EXPECT_FALSE(client.SignedIn());
  }
}

TEST(OrcaAccountClient, AnAnswerThatCannotBeUsedDoesNotSignIn)
{
  for (const char* body :
       {"", "[]", "nonsense", R"({"name":"Ava","registered":true})",
        R"({"name":"Ava","registered":true,"token":"short"})",
        R"({"name":"Ava","registered":true,"token":7})",
        R"({"name":"Ava","registered":true,"token":"has spaces in it, which no token has"})"})
  {
    FakeServer server;
    server.Answer("/v1/account/enter", 200, body);
    Client client(SITE, server.Wire());
    const Result result = client.Enter("Ava", PASSWORD);
    EXPECT_FALSE(result.ok) << body;
    EXPECT_EQ(result.code, "bad-answer") << body;
    EXPECT_FALSE(result.error.empty());
    EXPECT_FALSE(client.SignedIn()) << body;
  }
}

TEST(OrcaAccountClient, TheServersErrorTextIsCleanedAndBounded)
{
  FakeServer server;
  server.Answer("/v1/account/enter", 401,
                "{\"error\":\"Wrong\\u0007 pass\\nword. " + std::string(500, 'x') +
                    "\",\"code\":\"password\"}");
  Client client(SITE, server.Wire());
  const Result result = client.Enter("Ava", PASSWORD);
  EXPECT_EQ(result.code, "password");
  EXPECT_EQ(result.error.size(), 200u);
  EXPECT_TRUE(result.error.starts_with("Wrong password. xxx"));
}

TEST(OrcaAccountClient, ANameWithQuotesIsSentAsOneJsonText)
{
  FakeServer server;
  server.Answer("/v1/account/enter", 200, R"({"name":"x","registered":false})");
  Client client(SITE, server.Wire());
  EXPECT_TRUE(client.Enter("A\"b\\c", "").ok);
  EXPECT_EQ(server.Last("/v1/account/enter").body, R"({"name":"A\"b\\c"})");
}

TEST(OrcaAccountClient, TheTokenGoesInTheHeaderOnly)
{
  FakeServer server;
  Client client(SITE, server.Wire());
  SignIn(&server, &client);
  server.Answer("/v1/social/friends", 200,
                R"({"friends":[{"name":"Ben","state":"match","watch_id":"g7"},)"
                R"({"name":"Cleo","state":"offline"}],"requests_in":["Dax"],"requests_out":["Eve"]})");
  std::vector<Friend> friends;
  std::vector<std::string> in, out;
  const Result result = client.Friends(&friends, &in, &out);
  ASSERT_TRUE(result.ok) << result.code;
  ASSERT_EQ(friends.size(), 2u);
  EXPECT_EQ(friends[0].name, "Ben");
  EXPECT_EQ(friends[0].state, "match");
  EXPECT_EQ(friends[0].watch_id, "g7");
  EXPECT_EQ(friends[1].name, "Cleo");
  EXPECT_EQ(friends[1].state, "offline");
  EXPECT_EQ(in, (std::vector<std::string>{"Dax"}));
  EXPECT_EQ(out, (std::vector<std::string>{"Eve"}));

  const Request sent = server.Last("/v1/social/friends");
  EXPECT_EQ(sent.method, "GET");
  EXPECT_EQ(sent.url, SITE + "/v1/social/friends");
  EXPECT_EQ(sent.bearer, TOKEN);
  EXPECT_TRUE(sent.body.empty());
  ExpectNeverInAnAddress(server, TOKEN);
  for (const Request& request : server.seen)
    EXPECT_EQ(request.body.find(TOKEN), std::string::npos) << request.url;
  // The server was asked once whether it has accounts, not before every call.
  EXPECT_EQ(server.Count("/v1/status"), 1u);
}

TEST(OrcaAccountClient, AFriendsAnswerThatIsNotOneChangesNothing)
{
  FakeServer server;
  Client client(SITE, server.Wire());
  SignIn(&server, &client);
  server.Answer("/v1/social/friends", 200, R"({"friends":"none"})");
  std::vector<Friend> friends{Friend{"Kept", "idle", ""}};
  std::vector<std::string> in{"Kept"};
  const Result result = client.Friends(&friends, &in, nullptr);
  EXPECT_FALSE(result.ok);
  EXPECT_EQ(result.code, "bad-answer");
  EXPECT_EQ(NamesOf(friends), (std::vector<std::string>{"Kept"}));
  EXPECT_EQ(in, (std::vector<std::string>{"Kept"}));
}

// ---- Avatars (the owner, 2026-12-25) ----

TEST(OrcaAccountAvatar, TheNumbersThatAreAvatars)
{
  for (int number = 0; number <= 78; ++number)
    EXPECT_TRUE(ValidAvatar(number)) << number;
  EXPECT_TRUE(ValidAvatar(999));
  for (int number : {-1, 79, 80, 100, 998, 1000, 9999, -999})
  {
    EXPECT_FALSE(ValidAvatar(number)) << number;
    // Anything else is shown as .000.
    EXPECT_EQ(AvatarOrDefault(number), 0) << number;
  }
  EXPECT_EQ(AvatarOrDefault(41), 41);
  EXPECT_EQ(AvatarOrDefault(999), 999);
  EXPECT_EQ(AVATAR_DEFAULT, 0);
}

TEST(OrcaAccountAvatar, ThePickersOrderIsZeroToSeventyEightThenNineNineNine)
{
  // "include 999 to make it an even 80": .000 to .078 in order, then .999 last.
  EXPECT_EQ(AVATAR_COUNT, 80);
  for (int place = 0; place <= 78; ++place)
  {
    EXPECT_EQ(AvatarAt(place), place);
    EXPECT_EQ(AvatarPlace(place), place);
  }
  EXPECT_EQ(AvatarAt(79), 999);
  EXPECT_EQ(AvatarPlace(999), 79);
  // Every place holds an avatar, each one once; a place outside holds .000.
  std::map<int, int> seen;
  for (int place = 0; place < AVATAR_COUNT; ++place)
  {
    EXPECT_TRUE(ValidAvatar(AvatarAt(place))) << place;
    ++seen[AvatarAt(place)];
  }
  EXPECT_EQ(seen.size(), 80u);
  EXPECT_EQ(AvatarAt(-1), 0);
  EXPECT_EQ(AvatarAt(80), 0);
  EXPECT_EQ(AvatarPlace(500), 0);
}

TEST(OrcaAccountAvatar, ReadingTheNumberOfAReply)
{
  EXPECT_EQ(ParseAvatar(R"({"name":"Ava","registered":true,"token":"t","avatar":22})"), 22);
  EXPECT_EQ(ParseAvatar(R"({"avatar":0})"), 0);
  EXPECT_EQ(ParseAvatar(R"({"avatar":999})"), 999);
  // A server of before avatars sends no such field.
  EXPECT_EQ(ParseAvatar(R"({"name":"Ava","registered":true,"token":"t"})"), -1);
  for (const char* body : {R"({"avatar":79})", R"({"avatar":-1})", R"({"avatar":22.5})",
                           R"({"avatar":"22"})", R"({"avatar":true})", R"({"avatar":null})",
                           R"({"avatar":[22]})", R"({"avatar":1e300})", R"([22])", "", "22"})
  {
    EXPECT_EQ(ParseAvatar(body), -1) << body;
  }
}

TEST(OrcaAccountAvatar, TheSignInReplyCarriesItAndAnOlderServersDoesNot)
{
  FakeServer server;
  Client client(SITE, server.Wire());
  // Not signed in: none.
  EXPECT_EQ(client.Avatar(), -1);
  server.Answer("/v1/account/enter", 200,
                R"({"name":"Ava","registered":true,"token":")" + TOKEN + R"(","avatar":41})");
  ASSERT_TRUE(client.Enter("Ava", PASSWORD).ok);
  EXPECT_EQ(client.Avatar(), 41);
  // The same server without the field (one of before avatars): signed in all the same, no number.
  SignIn(&server, &client);
  EXPECT_TRUE(client.SignedIn());
  EXPECT_EQ(client.Avatar(), -1);
  // A guest's reply has none, whatever it says.
  server.Answer("/v1/account/enter", 200, R"({"name":"Gus","registered":false,"avatar":5})");
  ASSERT_TRUE(client.Enter("Gus", "").ok);
  EXPECT_FALSE(client.SignedIn());
  EXPECT_EQ(client.Avatar(), -1);
}

TEST(OrcaAccountAvatar, SettingItSendsTheNumberWithTheToken)
{
  FakeServer server;
  Client client(SITE, server.Wire());
  // Not signed in: nothing is sent.
  EXPECT_EQ(client.SetAvatar(5).code, "signin");
  EXPECT_EQ(server.Count("/v1/account/avatar"), 0u);
  SignIn(&server, &client);
  // A number that is no avatar never leaves.
  for (int number : {-1, 79, 998, 1000})
    EXPECT_EQ(client.SetAvatar(number).code, "bad-avatar") << number;
  EXPECT_EQ(server.Count("/v1/account/avatar"), 0u);

  server.Answer("/v1/account/avatar", 200, R"({"avatar":999})");
  const Result result = client.SetAvatar(999);
  ASSERT_TRUE(result.ok) << result.code;
  const Request sent = server.Last("/v1/account/avatar");
  EXPECT_EQ(sent.method, "POST");
  EXPECT_EQ(sent.body, R"({"avatar":999})");
  EXPECT_EQ(sent.bearer, TOKEN);
  EXPECT_EQ(client.Avatar(), 999);
  ExpectNeverInAnAddress(server, TOKEN);

  // Refused: the number the server holds stays.
  server.Answer("/v1/account/avatar", 400, R"({"error":"no","code":"bad-avatar"})");
  EXPECT_FALSE(client.SetAvatar(7).ok);
  EXPECT_EQ(client.Avatar(), 999);
  EXPECT_TRUE(client.SignedIn());
}

TEST(OrcaAccountAvatar, AServerOfBeforeAvatarsAnswers404AndStaysSignedIn)
{
  FakeServer server;
  Client client(SITE, server.Wire());
  SignIn(&server, &client);
  // The fake server answers 404 with "{}" to a path it does not know, as the server of before.
  const Result result = client.SetAvatar(30);
  EXPECT_FALSE(result.ok);
  EXPECT_EQ(result.status, 404);
  EXPECT_TRUE(result.code.empty());
  EXPECT_TRUE(client.SignedIn());
  EXPECT_EQ(client.Avatar(), -1);
}

TEST(OrcaAccountAvatar, TheFriendsAnswerWithAvatars)
{
  const std::string body =
      R"({"friends":[{"name":"Ben","state":"match","avatar":30,"watch_id":"g7"},)"
      R"({"name":"Cleo","state":"offline","avatar":999},{"name":"Dov","state":"idle"},)"
      R"({"name":"Eli","state":"idle","avatar":79},{"name":"Fay","state":"idle","avatar":"7"}],)"
      R"("requests_in":["Gil","Hana"],"requests_out":["Ira"],"avatar":22,)"
      R"("request_avatars":{"Gil":41,"Ira":5,"Nobody":9}})";
  std::vector<Friend> friends;
  std::vector<std::string> in, out;
  FriendsExtra extra;
  ASSERT_TRUE(ParseFriends(body, &friends, &in, &out, &extra));
  ASSERT_EQ(friends.size(), 5u);
  EXPECT_EQ(friends[0].avatar, 30);
  EXPECT_EQ(friends[0].watch_id, "g7");
  EXPECT_EQ(friends[1].avatar, 999);
  // No field, a number that is no avatar, a text: .000.
  EXPECT_EQ(friends[2].avatar, 0);
  EXPECT_EQ(friends[3].avatar, 0);
  EXPECT_EQ(friends[4].avatar, 0);
  EXPECT_EQ(extra.own_avatar, 22);
  EXPECT_EQ(in, (std::vector<std::string>{"Gil", "Hana"}));
  // One for each name, in the lists' order; a name the object does not have gets .000.
  EXPECT_EQ(extra.in_avatars, (std::vector<int>{41, 0}));
  EXPECT_EQ(extra.out_avatars, (std::vector<int>{5}));
}

TEST(OrcaAccountAvatar, TheFriendsAnswerOfAServerOfBeforeAvatars)
{
  // No "avatar" anywhere: read as before, everybody has .000, and the own one is not known.
  const std::string body = R"({"friends":[{"name":"Ben","state":"match","watch_id":"g7"},)"
                           R"({"name":"Cleo","state":"offline"}],)"
                           R"("requests_in":["Dax"],"requests_out":["Eve"]})";
  std::vector<Friend> friends;
  std::vector<std::string> in, out;
  FriendsExtra extra;
  extra.own_avatar = 55;
  ASSERT_TRUE(ParseFriends(body, &friends, &in, &out, &extra));
  ASSERT_EQ(friends.size(), 2u);
  EXPECT_EQ(friends[0].avatar, 0);
  EXPECT_EQ(friends[1].avatar, 0);
  EXPECT_EQ(friends[0].state, "match");
  EXPECT_EQ(extra.own_avatar, -1);
  EXPECT_EQ(extra.in_avatars, (std::vector<int>{0}));
  EXPECT_EQ(extra.out_avatars, (std::vector<int>{0}));
  // Things in the avatars' places that are not what they should be change nothing else.
  ASSERT_TRUE(ParseFriends(R"({"friends":["Ben"],"requests_in":["Dax"],"avatar":"x",)"
                           R"("request_avatars":[1,2]})",
                           &friends, &in, &out, &extra));
  EXPECT_EQ(NamesOf(friends), (std::vector<std::string>{"Ben"}));
  EXPECT_EQ(extra.own_avatar, -1);
  EXPECT_EQ(extra.in_avatars, (std::vector<int>{0}));
}

TEST(OrcaAccountAvatar, TheFriendsListTellsAKeptSessionItsOwnAvatar)
{
  FakeServer server;
  Client client(SITE, server.Wire());
  SignIn(&server, &client);
  EXPECT_EQ(client.Avatar(), -1);
  server.Answer("/v1/social/friends", 200,
                R"({"friends":[{"name":"Ben","state":"idle","avatar":30}],"requests_in":[],)"
                R"("requests_out":[],"avatar":64,"request_avatars":{}})");
  std::vector<Friend> friends;
  ASSERT_TRUE(client.Friends(&friends, nullptr, nullptr).ok);
  ASSERT_EQ(friends.size(), 1u);
  EXPECT_EQ(friends[0].avatar, 30);
  EXPECT_EQ(client.Avatar(), 64);
}

TEST(OrcaAccountClient, AddAcceptDeclineRemove)
{
  FakeServer server;
  Client client(SITE, server.Wire());
  SignIn(&server, &client);
  for (const char* path :
       {"/v1/social/add", "/v1/social/accept", "/v1/social/decline", "/v1/social/remove"})
  {
    server.Answer(path, 200, "{}");
  }
  EXPECT_TRUE(client.Add("Ben").ok);
  EXPECT_TRUE(client.Accept("Cleo").ok);
  EXPECT_TRUE(client.Decline("Dax").ok);
  EXPECT_TRUE(client.Remove("Eve").ok);
  const std::pair<const char*, const char*> sent[] = {{"/v1/social/add", R"({"name":"Ben"})"},
                                                      {"/v1/social/accept", R"({"name":"Cleo"})"},
                                                      {"/v1/social/decline", R"({"name":"Dax"})"},
                                                      {"/v1/social/remove", R"({"name":"Eve"})"}};
  for (const auto& [path, body] : sent)
  {
    const Request request = server.Last(path);
    EXPECT_EQ(request.method, "POST") << path;
    EXPECT_EQ(request.body, body) << path;
    EXPECT_EQ(request.bearer, TOKEN) << path;
  }
  ExpectNeverInAnAddress(server, TOKEN);

  // The server's refusals, in its words.
  server.Answer("/v1/social/add", 404, R"({"error":"No such account.","code":"no-account"})");
  const Result none = client.Add("Nobody");
  EXPECT_EQ(none.status, 404);
  EXPECT_EQ(none.code, "no-account");
  EXPECT_EQ(none.error, "No such account.");
  server.Answer("/v1/social/add", 409, R"({"error":"Your friends list is full.","code":"full"})");
  EXPECT_EQ(client.Add("Ben").code, "full");
  // Not a name at all: nothing is sent.
  const size_t before = server.seen.size();
  EXPECT_EQ(client.Add("").code, "bad-name");
  EXPECT_EQ(client.Remove("two\nlines").code, "bad-name");
  EXPECT_EQ(server.seen.size(), before);
}

TEST(OrcaAccountClient, TheNameSearchNeedsTwoCharacters)
{
  FakeServer server;
  Client client(SITE, server.Wire());
  SignIn(&server, &client);
  server.Answer("/v1/social/search", 200, R"({"names":["or","Orla","forgotten"],"more":true})");
  std::vector<std::string> names{"kept"};
  bool more = false;
  const size_t before = server.seen.size();
  for (const char* q : {"", "o", " o ", "  ", "123456789012345678901"})
  {
    const Result result = client.Search(q, &names, &more);
    EXPECT_FALSE(result.ok) << q;
    EXPECT_EQ(result.code, "short") << q;
  }
  EXPECT_EQ(server.seen.size(), before);
  EXPECT_EQ(names, (std::vector<std::string>{"kept"}));

  // The owner's example: "or" finds "or" and "forgotten".
  const Result result = client.Search(" or ", &names, &more);
  ASSERT_TRUE(result.ok) << result.code;
  EXPECT_EQ(names, (std::vector<std::string>{"or", "Orla", "forgotten"}));
  EXPECT_TRUE(more);
  const Request sent = server.Last("/v1/social/search");
  EXPECT_EQ(sent.method, "POST");
  EXPECT_EQ(sent.body, R"({"q":"or"})");
  EXPECT_EQ(sent.bearer, TOKEN);
  // The text is in the body, not in the address.
  EXPECT_EQ(sent.url, SITE + "/v1/social/search");
}

TEST(OrcaAccountClient, ATokenTheServerNoLongerTakesIsForgotten)
{
  FakeServer server;
  Client client(SITE, server.Wire());
  SignIn(&server, &client);
  server.Answer("/v1/social/friends", 401, R"({"error":"Sign in again.","code":"signin"})");
  const Result result = client.Friends(nullptr, nullptr, nullptr);
  EXPECT_FALSE(result.ok);
  EXPECT_EQ(result.status, 401);
  EXPECT_EQ(result.code, "signin");
  EXPECT_FALSE(client.SignedIn());
  EXPECT_TRUE(client.Token().empty());
  // The name stays, for the sign-in window.
  EXPECT_EQ(client.Name(), "Ava");
  // And the dead token is not sent again.
  const size_t before = server.seen.size();
  EXPECT_EQ(client.Friends(nullptr, nullptr, nullptr).code, "signin");
  EXPECT_EQ(server.seen.size(), before);
}

TEST(OrcaAccountClient, AWrongPasswordElsewhereDoesNotSignThisOneOut)
{
  // 401 with another word than "signin" says nothing about the token.
  FakeServer server;
  Client client(SITE, server.Wire());
  SignIn(&server, &client);
  server.Answer("/v1/social/friends", 401, R"({"error":"No.","code":"password"})");
  EXPECT_FALSE(client.Friends(nullptr, nullptr, nullptr).ok);
  EXPECT_TRUE(client.SignedIn());
}

TEST(OrcaAccountClient, SigningOutDropsTheTokenOnBothSides)
{
  FakeServer server;
  Client client(SITE, server.Wire());
  SignIn(&server, &client);
  server.Answer("/v1/account/signout", 200, "{}");
  const Result result = client.SignOut();
  EXPECT_TRUE(result.ok);
  EXPECT_FALSE(client.SignedIn());
  EXPECT_TRUE(client.Token().empty());
  EXPECT_TRUE(client.Name().empty());
  const Request sent = server.Last("/v1/account/signout");
  EXPECT_EQ(sent.method, "POST");
  EXPECT_EQ(sent.bearer, TOKEN);
  EXPECT_EQ(sent.body.find(TOKEN), std::string::npos);
  ExpectNeverInAnAddress(server, TOKEN);

  // Signing out twice, or as a guest, asks nothing of the server.
  const size_t before = server.seen.size();
  EXPECT_TRUE(client.SignOut().ok);
  EXPECT_EQ(server.seen.size(), before);
}

TEST(OrcaAccountClient, SigningOutWorksWithoutTheServer)
{
  FakeServer server;
  Client client(SITE, server.Wire());
  SignIn(&server, &client);
  server.up = false;
  EXPECT_TRUE(client.SignOut().ok);
  EXPECT_FALSE(client.SignedIn());
}

TEST(OrcaAccountClient, EnteringAgainEndsTheOlderSessionFirst)
{
  FakeServer server;
  Client client(SITE, server.Wire());
  SignIn(&server, &client);
  server.Answer("/v1/account/signout", 200, "{}");
  server.Answer("/v1/account/enter", 200, SignedInAnswer("Ben", OTHER_TOKEN));
  server.seen.clear();
  ASSERT_TRUE(client.Enter("Ben", PASSWORD).ok);
  ASSERT_EQ(server.seen.size(), 2u);
  EXPECT_EQ(PathOf(server.seen[0].url), "/v1/account/signout");
  EXPECT_EQ(server.seen[0].bearer, TOKEN);
  EXPECT_EQ(PathOf(server.seen[1].url), "/v1/account/enter");
  EXPECT_TRUE(server.seen[1].bearer.empty());
  EXPECT_EQ(client.Name(), "Ben");
  EXPECT_EQ(client.Token(), OTHER_TOKEN);
}

// ---- The kept session ----

TEST(OrcaAccountSession, TheTextThatIsSealed)
{
  const Session session{"Ava", TOKEN};
  const std::string plain = SessionStore::Encode("https://match.example", session);
  const std::optional<Session> back = SessionStore::Decode(plain, "https://match.example");
  ASSERT_TRUE(back.has_value());
  EXPECT_EQ(back->name, "Ava");
  EXPECT_EQ(back->token, TOKEN);

  // Another server's session is nobody's here.
  EXPECT_FALSE(SessionStore::Decode(plain, "https://other.example").has_value());
  EXPECT_FALSE(SessionStore::Decode(plain, "https://match.example:8443").has_value());
  EXPECT_FALSE(SessionStore::Decode(plain, "").has_value());

  for (const char* bad :
       {"", "nonsense", "[]", R"({"v":2,"origin":"https://match.example","name":"Ava","token":"0123456789abcdefghij"})",
        R"({"origin":"https://match.example","name":"Ava","token":"0123456789abcdefghij"})",
        R"({"v":1,"origin":"https://match.example","name":"","token":"0123456789abcdefghij"})",
        R"({"v":1,"origin":"https://match.example","name":"Ava","token":"short"})",
        R"({"v":1,"origin":"https://match.example","name":"Ava"})",
        R"({"v":1,"origin":"https://match.example","name":7,"token":"0123456789abcdefghij"})"})
  {
    EXPECT_FALSE(SessionStore::Decode(bad, "https://match.example").has_value()) << bad;
  }
  // A session for a site that is not secure is never loaded.
  const std::string plain_http = SessionStore::Encode("http://match.example", session);
  EXPECT_FALSE(SessionStore::Decode(plain_http, "http://match.example").has_value());
}

TEST(OrcaAccountSession, KeptSealedAndOnlyForItsOwnServer)
{
  UserFolder user;
  const std::string path = SessionStore::Path();
  EXPECT_EQ(path, File::GetUserPath(D_CONFIG_IDX) + "SubspaceSession.bin");
  EXPECT_FALSE(SessionStore::Load(SITE).has_value());

  const Session session{"Ava", TOKEN};
  if (!SessionStore::CanSeal())
  {
    // No data protection here: nothing is written at all.
    EXPECT_FALSE(SessionStore::Save(SITE, session));
    EXPECT_FALSE(File::Exists(path));
    return;
  }
  ASSERT_TRUE(SessionStore::Save(SITE, session));
  std::string file;
  ASSERT_TRUE(File::ReadFileToString(path, file));
  EXPECT_TRUE(file.starts_with("SSN1"));
  // Neither the token nor the name can be read in the file.
  EXPECT_EQ(file.find(TOKEN), std::string::npos);
  EXPECT_EQ(file.find("Ava"), std::string::npos);
  EXPECT_EQ(file.find("match.example"), std::string::npos);

  const std::optional<Session> back = SessionStore::Load(SITE);
  ASSERT_TRUE(back.has_value());
  EXPECT_EQ(back->name, "Ava");
  EXPECT_EQ(back->token, TOKEN);
  // The same server, written another way.
  EXPECT_TRUE(SessionStore::Load("https://MATCH.example:443").has_value());
  // Any other address gets nothing: the token is never sent there.
  for (const char* other : {"https://other.example", "https://match.example:8443",
                            "http://match.example", "http://127.0.0.1:8765", ""})
  {
    EXPECT_FALSE(SessionStore::Load(other).has_value()) << other;
  }

  // Signing out of another server leaves this session alone.
  SessionStore::Clear("https://other.example");
  EXPECT_TRUE(SessionStore::Load(SITE).has_value());
  SessionStore::Clear(SITE);
  EXPECT_FALSE(File::Exists(path));
  EXPECT_FALSE(SessionStore::Load(SITE).has_value());
}

TEST(OrcaAccountSession, WhatCannotBeKeptOrRead)
{
  UserFolder user;
  const std::string path = SessionStore::Path();
  EXPECT_FALSE(SessionStore::Save("http://match.example", Session{"Ava", TOKEN}));
  EXPECT_FALSE(SessionStore::Save(SITE, Session{"Ava", ""}));
  EXPECT_FALSE(SessionStore::Save(SITE, Session{"Ava", "short"}));
  EXPECT_FALSE(SessionStore::Save(SITE, Session{"", TOKEN}));
  EXPECT_FALSE(File::Exists(path));

  // A damaged file, a file that is not sealed, a file that is far too long.
  for (const std::string& text :
       {std::string("SSN1 this was never sealed"), std::string("nonsense"), std::string(),
        SessionStore::Encode(Origin(SITE), Session{"Ava", TOKEN}),
        "SSN1" + SessionStore::Encode(Origin(SITE), Session{"Ava", TOKEN}),
        std::string(100000, 'x')})
  {
    ASSERT_TRUE(File::WriteStringToFile(path, text));
    EXPECT_FALSE(SessionStore::Load(SITE).has_value()) << text.substr(0, 40);
  }
  // Clearing removes a file that cannot be read.
  ASSERT_TRUE(File::WriteStringToFile(path, "SSN1 this was never sealed"));
  SessionStore::Clear(SITE);
  EXPECT_FALSE(File::Exists(path));

  std::string plain;
  EXPECT_FALSE(SessionStore::Unseal("", &plain));
  EXPECT_FALSE(SessionStore::Unseal("this was never sealed", &plain));
  if (SessionStore::CanSeal())
  {
    std::string sealed;
    ASSERT_TRUE(SessionStore::Seal("some text", &sealed));
    EXPECT_NE(sealed, "some text");
    ASSERT_TRUE(SessionStore::Unseal(sealed, &plain));
    EXPECT_EQ(plain, "some text");
    // One changed byte and it is not opened.
    sealed[sealed.size() / 2] = static_cast<char>(sealed[sealed.size() / 2] ^ 0x55);
    EXPECT_FALSE(SessionStore::Unseal(sealed, &plain));
  }
}

TEST(OrcaAccountSession, TheLauncherStartsSignedInFromTheKeptSession)
{
  if (!SessionStore::CanSeal())
    return;
  UserFolder user;
  ASSERT_TRUE(SessionStore::Save(SITE, Session{"Ava", TOKEN}));
  {
    // Reading the kept session asks nothing of the network.
    Client client(SITE);
    EXPECT_TRUE(client.SignedIn());
    EXPECT_EQ(client.Name(), "Ava");
    EXPECT_EQ(client.Token(), TOKEN);
  }
  {
    // For another server address the launcher is signed out.
    Client client("https://other.example");
    EXPECT_FALSE(client.SignedIn());
    EXPECT_TRUE(client.Name().empty());
  }
}

// ---- The lists the windows show ----

TEST(OrcaAccountSocial, ReadingTheFriendsAnswer)
{
  const std::string body =
      R"({"friends":[{"name":"Ben","state":"match","watch_id":"g7"},)"
      R"({"name":"Cleo","state":"idle"},)"
      R"({"name":"Dax","state":"offline","watch_id":"g9"},)"
      R"({"name":"","state":"idle"},)"
      R"({"name":"Eve","state":"dancing"},)"
      R"({"state":"idle"},)"
      R"(7,)"
      R"("Finn",)"
      R"({"name":"Gus","state":"room","watch_id":"not an id"},)"
      R"({"name":"Hal","state":"room","watch_id":7}],)"
      R"("requests_in":["Ida",{"name":"Jo"},7,""],"requests_out":["Kit"],"more":"ignored"})";
  std::vector<Friend> friends;
  std::vector<std::string> in, out;
  ASSERT_TRUE(ParseFriends(body, &friends, &in, &out));
  EXPECT_EQ(NamesOf(friends),
            (std::vector<std::string>{"Ben", "Cleo", "Dax", "Eve", "Finn", "Gus", "Hal"}));
  EXPECT_EQ(friends[0].state, "match");
  EXPECT_EQ(friends[0].watch_id, "g7");
  EXPECT_EQ(friends[1].state, "idle");
  EXPECT_TRUE(friends[1].watch_id.empty());
  // Somebody who is not playing has no game to watch, whatever the row says.
  EXPECT_EQ(friends[2].state, "offline");
  EXPECT_TRUE(friends[2].watch_id.empty());
  // A state not known here is "offline".
  EXPECT_EQ(friends[3].state, "offline");
  EXPECT_EQ(friends[4].state, "offline");
  EXPECT_EQ(friends[5].state, "room");
  EXPECT_TRUE(friends[5].watch_id.empty());
  EXPECT_TRUE(friends[6].watch_id.empty());
  EXPECT_EQ(in, (std::vector<std::string>{"Ida", "Jo"}));
  EXPECT_EQ(out, (std::vector<std::string>{"Kit"}));

  // Without the request lists: empty ones.
  ASSERT_TRUE(ParseFriends(R"({"friends":[]})", &friends, &in, &out));
  EXPECT_TRUE(friends.empty());
  EXPECT_TRUE(in.empty());
  EXPECT_TRUE(out.empty());
  // Any of the three may be left out.
  EXPECT_TRUE(ParseFriends(R"({"friends":["Ben"]})", nullptr, nullptr, nullptr));
}

TEST(OrcaAccountSocial, AnAnswerThatIsNotAFriendsListChangesNothing)
{
  for (const char* body : {"", "nonsense", "[]", "{}", R"({"friends":7})", R"({"friends":{}})",
                           R"({"friends":[],"requests_in":"Ida"})",
                           R"({"friends":[],"requests_out":{}})"})
  {
    std::vector<Friend> friends{Friend{"Kept", "idle", ""}};
    std::vector<std::string> in{"Kept"}, out{"Kept"};
    EXPECT_FALSE(ParseFriends(body, &friends, &in, &out)) << body;
    EXPECT_EQ(friends.size(), 1u) << body;
    EXPECT_EQ(in.size(), 1u) << body;
    EXPECT_EQ(out.size(), 1u) << body;
  }
}

TEST(OrcaAccountSocial, AVeryLongFriendsAnswerIsCut)
{
  std::string body = R"({"friends":[)";
  for (int i = 0; i < 1000; ++i)
    body += std::string(i == 0 ? "" : ",") + "{\"name\":\"F" + std::to_string(i) +
            "\",\"state\":\"idle\"}";
  body += R"(],"requests_in":[)";
  for (int i = 0; i < 1000; ++i)
    body += std::string(i == 0 ? "" : ",") + "\"R" + std::to_string(i) + "\"";
  body += "]}";
  std::vector<Friend> friends;
  std::vector<std::string> in;
  ASSERT_TRUE(ParseFriends(body, &friends, &in, nullptr));
  EXPECT_EQ(friends.size(), 400u);
  EXPECT_EQ(in.size(), 100u);
  EXPECT_EQ(friends.front().name, "F0");
}

TEST(OrcaAccountSocial, OnlineNowShowsTheFriendsThatAreOnlineByName)
{
  const std::vector<Friend> friends{Friend{"Cleo", "idle", ""}, Friend{"ben", "match", "g7"},
                                    Friend{"Dax", "offline", ""}, Friend{"Ava", "room", ""},
                                    Friend{"Eve", "", ""}, Friend{"Finn", "dancing", ""}};
  EXPECT_TRUE(Online(friends[0]));
  EXPECT_TRUE(Online(friends[1]));
  EXPECT_FALSE(Online(friends[2]));
  EXPECT_TRUE(Online(friends[3]));
  EXPECT_FALSE(Online(friends[4]));
  EXPECT_FALSE(Online(friends[5]));
  const std::vector<Friend> online = OnlineNow(friends);
  EXPECT_EQ(NamesOf(online), (std::vector<std::string>{"Ava", "ben", "Cleo"}));
  EXPECT_EQ(online[1].state, "match");
  EXPECT_EQ(online[1].watch_id, "g7");
  EXPECT_TRUE(OnlineNow({}).empty());
}

TEST(OrcaAccountSocial, TheFriendsListSearchBar)
{
  const std::vector<Friend> friends{Friend{"Cleo", "idle", ""}, Friend{"Ben", "match", ""},
                                    Friend{"Clement", "offline", ""}, Friend{"Mac Leod", "", ""}};
  EXPECT_EQ(NamesOf(FilterFriends(friends, "")),
            (std::vector<std::string>{"Cleo", "Ben", "Clement", "Mac Leod"}));
  EXPECT_EQ(NamesOf(FilterFriends(friends, "cle")), (std::vector<std::string>{"Cleo", "Clement"}));
  EXPECT_EQ(NamesOf(FilterFriends(friends, "  LEO ")),
            (std::vector<std::string>{"Cleo", "Mac Leod"}));
  EXPECT_EQ(NamesOf(FilterFriends(friends, "c l")), (std::vector<std::string>{"Mac Leod"}));
  EXPECT_TRUE(FilterFriends(friends, "zed").empty());
}

TEST(OrcaAccountSocial, TheSpectateFilterGoesByTheFriendsGameIds)
{
  const std::vector<Friend> friends{Friend{"Cleo", "match", "g9"}, Friend{"Ben", "match", "g7"},
                                    Friend{"Dax", "match", "g7"}, Friend{"Ava", "room", ""},
                                    Friend{"Eve", "match", "not an id"}};
  EXPECT_EQ(WatchIds(friends), (std::vector<std::string>{"g7", "g9"}));
  EXPECT_TRUE(WatchIds({}).empty());
}

TEST(OrcaAccountSocial, ReadingTheSearchAnswer)
{
  std::vector<std::string> names;
  bool more = true;
  ASSERT_TRUE(ParseSearch(R"({"names":["or","forgotten",7,"",{"name":"Orla"}],"more":false})",
                          &names, &more));
  EXPECT_EQ(names, (std::vector<std::string>{"or", "forgotten", "Orla"}));
  EXPECT_FALSE(more);
  ASSERT_TRUE(ParseSearch(R"({"names":[]})", &names, &more));
  EXPECT_TRUE(names.empty());
  EXPECT_FALSE(more);
  ASSERT_TRUE(ParseSearch(R"({"names":["or"],"more":true})", &names, &more));
  EXPECT_TRUE(more);

  // More names than one search shows: cut, and "more" says so.
  std::string body = R"({"names":[)";
  for (int i = 0; i < 50; ++i)
    body += std::string(i == 0 ? "" : ",") + "\"or" + std::to_string(i) + "\"";
  body += R"(],"more":false})";
  ASSERT_TRUE(ParseSearch(body, &names, &more));
  EXPECT_EQ(names.size(), SEARCH_MOST_NAMES);
  EXPECT_TRUE(more);

  for (const char* bad : {"", "[]", "{}", R"({"names":"or"})"})
  {
    names = {"kept"};
    EXPECT_FALSE(ParseSearch(bad, &names, &more)) << bad;
    EXPECT_EQ(names, (std::vector<std::string>{"kept"})) << bad;
  }
}

TEST(OrcaAccountSocial, WhatTheInviterIsTold)
{
  // The owner's words.
  EXPECT_EQ(ResultMessage("Ben", "in-match"), "Ben is already in a match.");
  EXPECT_EQ(ResultMessage("Ben", "timeout"), "Ben did not answer.");
  EXPECT_FALSE(ResultMessage("Ben", "offline").empty());
  EXPECT_FALSE(ResultMessage("Ben", "busy").empty());
  EXPECT_FALSE(ResultMessage("Ben", "declined").empty());
  for (const char* r : {"offline", "busy", "declined"})
    EXPECT_TRUE(ResultMessage("Ben", r).starts_with("Ben ")) << r;
  // Nothing to say.
  EXPECT_TRUE(ResultMessage("Ben", "sent").empty());
  EXPECT_TRUE(ResultMessage("Ben", "accepted").empty());
  EXPECT_TRUE(ResultMessage("Ben", "a-new-word").empty());
}

TEST(OrcaAccountSocial, AFullRoomInvitesToWatch)
{
  EXPECT_FALSE(WatchInvite(0));
  EXPECT_FALSE(WatchInvite(1));
  EXPECT_FALSE(WatchInvite(3));
  EXPECT_TRUE(WatchInvite(4));
  EXPECT_TRUE(WatchInvite(5));
  EXPECT_EQ(MOST_INVITED, 3u);
  EXPECT_EQ(SEARCH_MIN, 2u);
}

// The owner, 2026-12-26: a friend who left a room of three was asked to watch when invited again.
TEST(OrcaAccountSocial, OnlyPlayersWhoAreInTheRoomFillIt)
{
  using Slots = std::array<u8, 4>;
  using Lobby = std::vector<std::pair<u8, std::string>>;
  const Lobby three{{1, "Ava"}, {2, "Ben"}, {3, "Cleo"}};
  EXPECT_EQ(CountPlayers(Slots{0, 0, 0, 0}, three, {}), 0);
  EXPECT_EQ(CountPlayers(Slots{1, 2, 3, 0}, three, {}), 3);
  EXPECT_EQ(CountPlayers(Slots{1, 2, 3, 0}, three, {"Dax"}), 3);
  // Cleo left, and her port was written back.
  const Lobby two{{1, "Ava"}, {2, "Ben"}};
  EXPECT_EQ(CountPlayers(Slots{1, 2, 3, 0}, two, {"Cleo"}), 2);
  // One player with two ports, and with all of them.
  EXPECT_EQ(CountPlayers(Slots{1, 2, 3, 3}, three, {}), 3);
  EXPECT_EQ(CountPlayers(Slots{2, 2, 2, 2}, three, {}), 1);
  // Her connection was lost and the lobby does not know it yet, once or twice.
  EXPECT_EQ(CountPlayers(Slots{1, 2, 3, 0}, three, {"cLEO"}), 2);
  const Lobby twice{{1, "Ava"}, {2, "Ben"}, {3, "Cleo"}, {4, "Cleo"}};
  EXPECT_EQ(CountPlayers(Slots{1, 2, 3, 4}, twice, {"Dax", "Cleo"}), 2);
  // Part of a name is another name.
  EXPECT_EQ(CountPlayers(Slots{1, 2, 3, 0}, three, {"Cle", "Cleo2", ""}), 3);
  // A room that is full stays full; a spectator has no port.
  const Lobby four{{1, "Ava"}, {2, "Ben"}, {3, "Cleo"}, {5, "Dax"}, {6, "Eve"}};
  EXPECT_EQ(CountPlayers(Slots{1, 2, 3, 5}, four, {"Finn"}), 4);
  EXPECT_TRUE(WatchInvite(CountPlayers(Slots{1, 2, 3, 5}, four, {"Eve"})));
}

// The owner, 2026-12-25: "Select up to 3 friends ... Inviting more than 3 friends will add the
// others as spectators."
TEST(OrcaAccountSocial, MoreThanThreeSelectedTheFirstThreePlayTheOthersWatch)
{
  using Orca::Account::PlayInvites;
  // No room yet: with the host, the first three fill a room of four.
  EXPECT_EQ(PlayInvites(0, false, 0), 0u);
  EXPECT_EQ(PlayInvites(1, false, 0), 1u);
  EXPECT_EQ(PlayInvites(3, false, 0), 3u);
  EXPECT_EQ(PlayInvites(4, false, 0), 3u);
  EXPECT_EQ(PlayInvites(5, false, 0), 3u);
  EXPECT_EQ(PlayInvites(12, false, 0), 3u);
  // The number of players counts only in a room.
  EXPECT_EQ(PlayInvites(5, false, 4), 3u);
  // In a room that is full everybody is asked to watch, as a fifth person is.
  EXPECT_EQ(PlayInvites(1, true, 4), 0u);
  EXPECT_EQ(PlayInvites(5, true, 4), 0u);
  EXPECT_EQ(PlayInvites(5, true, 5), 0u);
  // In a room that is not full: as before for up to three, the others watch.
  EXPECT_EQ(PlayInvites(2, true, 2), 2u);
  EXPECT_EQ(PlayInvites(3, true, 3), 3u);
  EXPECT_EQ(PlayInvites(5, true, 1), 3u);
  // Each message to the server still names three friends at most.
  EXPECT_EQ(MOST_INVITED_AT_ONCE, 12u);
  EXPECT_TRUE(InviteText({"A", "B", "C", "D"}, true).empty());
  EXPECT_FALSE(InviteText({"D", "E"}, true).empty());
}

// ---- The live connection's messages ----

TEST(OrcaAccountLive, WhatIsSentUp)
{
  // With the token the app says that it takes chat lines.
  EXPECT_EQ(AuthText(TOKEN), R"({"t":"auth","token":")" + TOKEN + R"(","chat":1})");
  EXPECT_TRUE(AuthText("").empty());
  EXPECT_TRUE(AuthText("not a token").empty());

  EXPECT_EQ(StateText("idle", ""), R"({"t":"state","s":"idle"})");
  EXPECT_EQ(StateText("room", "abc123"), R"({"t":"state","s":"room","room":"abc123"})");
  EXPECT_EQ(StateText("match", "g7"), R"({"t":"state","s":"match","room":"g7"})");
  // A game program that is no match (a replay, a watched game) is told beside the state.
  EXPECT_EQ(StateText("idle", "", true), R"({"t":"state","s":"idle","game":true})");
  EXPECT_EQ(StateText("room", "abc123", true),
            R"({"t":"state","s":"room","room":"abc123","game":true})");
  EXPECT_EQ(StateText("match", "g7", true), R"({"t":"state","s":"match","room":"g7"})");
  // No more chat lines can be held here until the game ends.
  EXPECT_EQ(StateText("match", "g7", false, true),
            R"({"t":"state","s":"match","room":"g7","full":true})");
  EXPECT_EQ(StateText("idle", "", true, true),
            R"({"t":"state","s":"idle","game":true,"full":true})");
  EXPECT_TRUE(StateText("offline", "").empty());
  EXPECT_TRUE(StateText("", "").empty());
  EXPECT_TRUE(StateText("room", "two words").empty());
  EXPECT_FALSE(StateText("room", std::string(32, 'r')).empty());
  EXPECT_TRUE(StateText("room", std::string(33, 'r')).empty());

  EXPECT_EQ(InviteText({"Ben"}, false), R"({"t":"invite","to":["Ben"],"watch":false})");
  EXPECT_EQ(InviteText({"Ben", "Cleo", "Dax"}, false),
            R"({"t":"invite","to":["Ben","Cleo","Dax"],"watch":false})");
  EXPECT_EQ(InviteText({"Ben"}, true), R"({"t":"invite","to":["Ben"],"watch":true})");
  // None, four, the same friend twice, something that is not a name.
  EXPECT_TRUE(InviteText({}, false).empty());
  EXPECT_TRUE(InviteText({"Ben", "Cleo", "Dax", "Eve"}, false).empty());
  EXPECT_TRUE(InviteText({"Ben", "Ben"}, false).empty());
  EXPECT_TRUE(InviteText({"Ben", ""}, false).empty());
  EXPECT_TRUE(InviteText({"two\nlines"}, false).empty());

  EXPECT_EQ(AnswerText("inv-1", false, true), R"({"t":"answer","id":"inv-1","accept":true})");
  EXPECT_EQ(AnswerText("inv-1", false, false), R"({"t":"answer","id":"inv-1","accept":false})");
  EXPECT_EQ(AnswerText("17", true, true), R"({"t":"answer","id":17,"accept":true})");
  EXPECT_EQ(AnswerText("17", false, true), R"({"t":"answer","id":"17","accept":true})");
  EXPECT_TRUE(AnswerText("", false, true).empty());
  EXPECT_TRUE(AnswerText("an id", false, true).empty());
  EXPECT_TRUE(AnswerText("1x", true, true).empty());

  EXPECT_EQ(HostCodeText("inv-1", false, "a1b2c3d4"),
            R"({"t":"host-code","id":"inv-1","code":"a1b2c3d4"})");
  EXPECT_EQ(HostCodeText("17", true, "A1B2C3D4"), R"({"t":"host-code","id":17,"code":"A1B2C3D4"})");
  EXPECT_TRUE(HostCodeText("inv-1", false, "").empty());
  EXPECT_TRUE(HostCodeText("inv-1", false, "abc").empty());
  EXPECT_TRUE(HostCodeText("inv-1", false, "a1b2 c3d4").empty());
  EXPECT_TRUE(HostCodeText("", false, "a1b2c3d4").empty());
}

TEST(OrcaAccountChat, WhatIsSentUp)
{
  EXPECT_EQ(ChatText("Kip Arden", 7, "hello"),
            R"({"t":"chat","n":7,"to":"Kip Arden","text":"hello"})");
  EXPECT_EQ(ChatText("Ben", 4294967295u, "say \"hi\" \\ <b>&amp;</b>"),
            R"({"t":"chat","n":4294967295,"to":"Ben","text":"say \"hi\" \\ <b>&amp;</b>"})");
  // 200 emoji go as UTF-8, not as escapes, and fit the server's 2048 bytes.
  std::string emoji;
  for (size_t i = 0; i < CHAT_CHARACTERS; ++i)
    emoji += "\xF0\x9F\x98\x80";
  ASSERT_EQ(emoji.size(), CHAT_BYTES);
  const std::string sent = ChatText("Ben", 1, emoji);
  EXPECT_NE(sent.find(emoji), std::string::npos);
  EXPECT_LE(sent.size(), 2048u);
  EXPECT_TRUE(ChatText("Ben", 1, "").empty());
  EXPECT_TRUE(ChatText("Ben", 1, emoji + "x").empty());
  EXPECT_TRUE(ChatText("", 1, "hello").empty());
  EXPECT_TRUE(ChatText("two\nlines", 1, "hello").empty());
}

TEST(OrcaAccountChat, WhatComesDown)
{
  EXPECT_FALSE(ParseDown(R"({"t":"ok","name":"Ava"})").chat);
  EXPECT_TRUE(ParseDown(R"({"t":"ok","name":"Ava","chat":1})").chat);

  const Down line = ParseDown(R"({"t":"chat","from":"Kip Arden","text":"<b>hi</b> \"you\""})");
  EXPECT_EQ(line.kind, Down::Kind::Chat);
  EXPECT_EQ(line.name, "Kip Arden");
  EXPECT_EQ(line.text, "<b>hi</b> \"you\"");
  // The longest line the server passes on.
  std::string emoji;
  for (size_t i = 0; i < CHAT_CHARACTERS; ++i)
    emoji += "\xF0\x9F\x98\x80";
  EXPECT_EQ(ParseDown(R"({"t":"chat","from":"Ben","text":")" + emoji + R"("})").text, emoji);

  const Down result = ParseDown(R"({"t":"chat-result","n":12,"r":"in-game"})");
  EXPECT_EQ(result.kind, Down::Kind::ChatOutcome);
  EXPECT_EQ(result.number, 12u);
  EXPECT_EQ(result.word, "in-game");

  for (const std::string& text :
       {std::string(R"({"t":"chat","text":"hi"})"), std::string(R"({"t":"chat","from":"Ben"})"),
        std::string(R"({"t":"chat","from":"","text":"hi"})"),
        std::string(R"({"t":"chat","from":"Ben","text":7})"),
        std::string(R"({"t":"chat","from":"Ben","text":""})"),
        R"({"t":"chat","from":"Ben","text":")" + std::string(CHAT_BYTES + 1, 'x') + R"("})",
        std::string(R"({"t":"chat-result","r":"sent"})"),
        std::string(R"({"t":"chat-result","n":-1,"r":"sent"})"),
        std::string(R"({"t":"chat-result","n":1.5,"r":"sent"})"),
        std::string(R"({"t":"chat-result","n":4294967296,"r":"sent"})"),
        std::string(R"({"t":"chat-result","n":1,"r":"Not A Word"})")})
  {
    EXPECT_EQ(ParseDown(text).kind, Down::Kind::Unknown) << text.substr(0, 80);
  }
}

TEST(OrcaAccountChat, WhatTheSenderIsTold)
{
  // The owner's words, letter for letter.
  EXPECT_EQ(ChatSentence("Kip Arden", "offline"),
            "(Kip Arden is offline and cannot receive messages.)");
  EXPECT_EQ(ChatSentence("Kip Arden", "in-game"), "(Kip Arden is currently in a game.)");
  EXPECT_TRUE(ChatSentence("Kip Arden", "sent").empty());
  // Every other word, also one not known here: the line did not arrive.
  for (const char* word : {"old-app", "limit", "busy", "bad", "no-answer", "a-new-word"})
    EXPECT_FALSE(ChatSentence("Kip Arden", word).empty()) << word;
  EXPECT_EQ(ChatSentence("Kip Arden", "no-answer"), "(Your message was not sent.)");
  // The friend's app can hold no more lines until the game ends.
  EXPECT_EQ(ChatSentence("Kip Arden", "full"), "(Your message was not sent.)");
}

TEST(OrcaAccountChat, FiveLinesInFiveSecondsToAllFriendsTogether)
{
  ChatGate gate;
  for (s64 i = 0; i < 5; ++i)
    EXPECT_TRUE(gate.Take(1000 + i * 100)) << i;
  EXPECT_FALSE(gate.Take(1500));
  EXPECT_FALSE(gate.Take(5999));
  // The first one is five seconds old: one more, not two.
  EXPECT_TRUE(gate.Take(6000));
  EXPECT_FALSE(gate.Take(6001));
  // A clock that jumped back: nobody waits for it.
  EXPECT_TRUE(gate.Take(10));
}

TEST(OrcaAccountChat, NothingIsTakenWithoutAConnection)
{
  Live signed_out(SITE, "", Callbacks{});
  EXPECT_FALSE(signed_out.HasChat());
  EXPECT_FALSE(signed_out.Chat("Ben", 1, "hello"));
}

TEST(OrcaAccountLive, AHostCodeIsLettersAndDigits)
{
  for (const char* code : {"a1b2", "a1b2c3d4", "A1B2C3D4", "0123456789abcdef"})
    EXPECT_TRUE(ValidHostCode(code)) << code;
  for (const char* code : {"", "abc", "0123456789abcdefg", "a1b2-c3d4", "a1b2 c3d4", "a1b2\n",
                           "192.168.0.1", "a1b2\"c3"})
  {
    EXPECT_FALSE(ValidHostCode(code)) << code;
  }
}

TEST(OrcaAccountLive, WhatComesDown)
{
  EXPECT_EQ(ParseDown(R"({"t":"ok"})").kind, Down::Kind::Ok);
  EXPECT_EQ(ParseDown(R"({"t":"pong"})").kind, Down::Kind::Pong);
  EXPECT_EQ(ParseDown(R"({"t":"changed"})").kind, Down::Kind::Changed);

  const Down invited = ParseDown(R"({"t":"invited","id":"inv-1","from":"Ben","watch":false})");
  EXPECT_EQ(invited.kind, Down::Kind::Invited);
  EXPECT_EQ(invited.id, "inv-1");
  EXPECT_FALSE(invited.id_is_number);
  EXPECT_EQ(invited.name, "Ben");
  EXPECT_FALSE(invited.watch);
  // A server that does not say how long it waits: 30 seconds.
  EXPECT_EQ(invited.seconds, 30);

  // An id that is a number goes back as a number.
  const Down numbered = ParseDown(R"({"t":"invited","id":17,"from":"Ben","watch":true})");
  EXPECT_EQ(numbered.kind, Down::Kind::Invited);
  EXPECT_EQ(numbered.id, "17");
  EXPECT_TRUE(numbered.id_is_number);
  EXPECT_TRUE(numbered.watch);
  EXPECT_EQ(AnswerText(numbered.id, numbered.id_is_number, true),
            R"({"t":"answer","id":17,"accept":true})");

  for (const char* r : {"sent", "in-match", "offline", "busy", "accepted", "declined", "timeout"})
  {
    const Down result = ParseDown(std::string(R"({"t":"result","id":"inv-1","to":"Cleo","r":")") +
                                  r + R"("})");
    EXPECT_EQ(result.kind, Down::Kind::Outcome) << r;
    EXPECT_EQ(result.id, "inv-1") << r;
    EXPECT_EQ(result.name, "Cleo") << r;
    EXPECT_EQ(result.word, r);
  }

  const Down join = ParseDown(R"({"t":"join","id":"inv-1","code":"a1b2c3d4","watch":true})");
  EXPECT_EQ(join.kind, Down::Kind::Join);
  EXPECT_EQ(join.id, "inv-1");
  EXPECT_EQ(join.code, "a1b2c3d4");
  EXPECT_TRUE(join.watch);

  const Down request = ParseDown(R"({"t":"request","from":"Dax"})");
  EXPECT_EQ(request.kind, Down::Kind::Request);
  EXPECT_EQ(request.name, "Dax");
  // Without a usable name it still says that the lists changed.
  EXPECT_EQ(ParseDown(R"({"t":"request"})").kind, Down::Kind::Changed);

  const Down refused = ParseDown(R"({"t":"error","code":"signin","error":"Sign in again."})");
  EXPECT_EQ(refused.kind, Down::Kind::Refused);
  EXPECT_EQ(refused.word, "signin");
  EXPECT_EQ(refused.text, "Sign in again.");
  EXPECT_EQ(ParseDown(R"({"t":"error"})").word, "error");
  EXPECT_TRUE(ParseDown(R"({"t":"error"})").text.empty());
  // The server's "ok" may say more (the account's name): still an "ok".
  EXPECT_EQ(ParseDown(R"({"t":"ok","name":"Ava"})").kind, Down::Kind::Ok);
}

// The owner, 2026-12-26: "increase room invite expiry from 30s to 60s".
TEST(OrcaAccountLive, AnInvitationSaysHowLongItWaits)
{
  EXPECT_EQ(INVITE_SECONDS, 60);
  const auto invited = [](const std::string& seconds) {
    return ParseDown(R"({"t":"invited","id":"inv-1","from":"Ben","watch":false,"seconds":)" +
                     seconds + "}");
  };
  EXPECT_EQ(invited("60").seconds, 60);
  EXPECT_EQ(invited("30").seconds, 30);
  EXPECT_EQ(invited("1").seconds, 1);
  // Not a time that can be used: as if it said none, and still an invitation.
  for (const char* seconds : {"0", "-5", "61", "\"60\"", "true", "null"})
  {
    const Down down = invited(seconds);
    EXPECT_EQ(down.kind, Down::Kind::Invited) << seconds;
    EXPECT_EQ(down.seconds, 30) << seconds;
  }
}

TEST(OrcaAccountLive, AMessageWithAPartThatCannotBeUsedIsNoMessage)
{
  for (const std::string& text :
       {std::string(), std::string("nonsense"), std::string("[]"), std::string("{}"),
        std::string(R"({"t":7})"), std::string(R"({"t":"a-new-kind","id":"inv-1"})"),
        // No id, an id that is not one, no name, a name that is not one.
        std::string(R"({"t":"invited","from":"Ben"})"),
        std::string(R"({"t":"invited","id":"an id","from":"Ben"})"),
        std::string(R"({"t":"invited","id":-1,"from":"Ben"})"),
        std::string(R"({"t":"invited","id":1.5,"from":"Ben"})"),
        std::string(R"({"t":"invited","id":true,"from":"Ben"})"),
        std::string(R"({"t":"invited","id":"inv-1"})"),
        std::string(R"({"t":"invited","id":"inv-1","from":""})"),
        std::string(R"({"t":"invited","id":"inv-1","from":7})"),
        std::string(R"({"t":"result","id":"inv-1","to":"Cleo"})"),
        std::string(R"({"t":"result","id":"inv-1","to":"Cleo","r":"Not A Word"})"),
        std::string(R"({"t":"result","id":"inv-1","r":"sent"})"),
        // A join without a host code, or with something that is not one: nothing is joined.
        std::string(R"({"t":"join","id":"inv-1"})"),
        std::string(R"({"t":"join","id":"inv-1","code":""})"),
        std::string(R"({"t":"join","id":"inv-1","code":"a1b2 --exec"})"),
        std::string(R"({"t":"join","id":"inv-1","code":7})"),
        std::string(R"({"t":"join","code":"a1b2c3d4"})"),
        // Longer than the server ever sends.
        R"({"t":"changed","pad":")" + std::string(3000, 'x') + R"("})"})
  {
    const Down down = ParseDown(text);
    EXPECT_EQ(down.kind, Down::Kind::Unknown) << text.substr(0, 80);
    EXPECT_TRUE(down.id.empty()) << text.substr(0, 80);
    EXPECT_TRUE(down.name.empty()) << text.substr(0, 80);
    EXPECT_TRUE(down.code.empty()) << text.substr(0, 80);
  }
}

TEST(OrcaAccountLive, NotStartedWithoutASecureSiteOrAToken)
{
  int calls = 0;
  Callbacks callbacks;
  callbacks.OnChanged = [&calls] { ++calls; };
  callbacks.OnLink = [&calls](bool) { ++calls; };
  {
    Live plain("http://match.example", TOKEN, callbacks);
    EXPECT_FALSE(plain.Connected());
    EXPECT_FALSE(plain.Invite({"Ben"}, false));
    EXPECT_FALSE(plain.Answer("inv-1", true));
    EXPECT_FALSE(plain.HostCode("inv-1", "a1b2c3d4"));
    plain.SetState("idle");
  }
  {
    Live signed_out(SITE, "", callbacks);
    EXPECT_FALSE(signed_out.Connected());
    EXPECT_FALSE(signed_out.Invite({"Ben"}, false));
  }
  EXPECT_EQ(calls, 0);
}
