// clientinfo.xml support for Gravity's unpatched client, rebuilt from the third-party "clientinfo" kit that used to be
// patched into the exe (unpatch REPORT patches A, C, T, U) plus the login packet tweaks that went with it (0007, Y).
// Gravity's WinMain calls InitializeServiceStrings, whose case 0/1 runs InitializeServiceConfiguration (hard-coded
// kRO addresses and GM lists); no clientinfo.xml reader is ever called. All state lives in this plugin.
// - A: the InitializeServiceStrings detour opens clientinfo.xml through CFile::Open (so CustomPaths' ClientInfo
//   setting still renames it) and parses it with Gravity's XmlDocument. Before the original it applies <clientinfo>'s
//   own tags as Gravity's ReadClientInfo does (servicetype, servertype, hideaccountlist, extendedslot, readfolder,
//   loading, viewhomepage): that function has no caller in the original, so the link drops it and plugins cannot call
//   it. Then it sets g_serviceType from connection 0's <langtype>, since the service type drives
//   InitializeServiceStrings. After the original (which may run InitializeServiceConfiguration and LoadEtcInfo) it
//   applies connection 0: address, port, domain, <aid>/<yellow> <admin> lists into g_adminAccountIds/g_monsterJobs
//   (monster jobs fall back to the admin list), <loading><image> screens (loading00.jpg if none) and
//   g_serviceFlag07 = langtype.
// - C (ServerList): with two or more <connection> entries, CLoginMode::SendMsg turns LMM_GOTOSELECTACCOUNT (the login
//   window's Cancel; argument2 201 still quits) into state 6 with the clientinfo list; CLoginMode::OnChangeState(6)
//   fills serverList from up to 8 <connection> entries (name from <display> else <address>, ^RRGGBB stripped) when
//   that list was asked for or (ServerList only) the char-server list has no 1..8 entries, as the kit did, then sets
//   each <balloon> on the list box after the original. LMM_SELECTSVR on that list applies the chosen connection and
//   returns to the login window (state 3).
// - ServerListFirst (WARP RestoreServiceSelect): the first OnChangeState(3) of the session, with two or more
//   connections, no <hideaccountlist> and no launcher password on the command line, becomes state 6 with that list,
//   so the server is picked before the ID/password window; picking one then opens the login window as above.
// - LoginCancelButton (WARP ShowCancelBtn): after UILoginWnd::OnCreate, with two or more connections, adds an
//   ID_CANCEL button under the Login button. WARP moved the exe's own btn_intro_b Cancel button; this client's login
//   window has none and never loads btn_intro_b, so it reuses the window's bt_join_normal/over/press bitmaps (those of
//   "Make account") with MSI_CANCEL as text. UILoginWnd::SendMsg turns ID_CANCEL into LMM_GOTOSELECTACCOUNT, which
//   opens the clientinfo list as in C.
// - While OnChangeState(4) runs, CConnection::Connect gets the clientinfo address, domain and
//   port instead of kRO's. Connect only resolves a host name in overrideAddress, and only as "host:port" (otherwise it
//   passes the text to inet_addr), so the detour always writes "<domain or address>:<port>" there: a host name in
//   <address> or a <domain> without a port then connects too (WARP AllowHostnameAddress).
// - Agency: with a clientinfo address or a FixedServer, LMM_SET_STATE_GET_EMAIL_ADDRESS to LOGIN_STATE_CONNECT_AGENCY
//   (the login window's OK on service type 0: Gravity's original sends 0x2735 with 38, which connects to kro-agency)
//   asks for LOGIN_STATE_CONNECT_ACCOUNT_SERVER instead, so the account login goes to that server. Left alone, a
//   FixedServer would receive the agency's ID_CT_AUTH packet, which an emulator answers by disconnecting.
// - 0007 (LoginVersionFlag): Gravity only reads g_serviceFlag07 as the version of the login packets (0x64, 0x825,
//   0xC0E and the ban notice), so it is set to 0x80000000 instead of the langtype. VersionCashShopBits ORs in 1 (NEMO
//   ExtendCashShop) and/or 2 (ExtendOldCashShop), the flags NEMO SendClientFlags sends when those patches are on.
// - FixedServer (NEMO SetHardcodedServerIp): every CConnection::Connect (account, character and map server alike)
//   goes to this host, whatever clientinfo.xml or the server's redirects say; the port only replaces the account
//   server's, since the character and map servers listen on the ports the server sends (forcing 6900 everywhere
//   sent the character server's 0x65 to rAthena's login server). Connect resolves a host name only as "host:port"
//   in overrideAddress, which the detour always fills.
// - Y (AlwaysSendLogin): OnChangeState(4) skips the 0x64 packet for service types 0, 12 and 18 right after
//   SendExecutableDigest. That detour hides the type (g_serviceType = -1 takes the plain-password path) until
//   CConnection::Send of the 0x64 packet, whose client type GetClientType then recomputes with the real service
//   type; the type is restored there or when OnChangeState returns.
// - SsoLogin (WARP UseSSOLogin): the reverse of Y, and it wins over it when both are on: the same detour shows every
//   other service type as 0 so OnChangeState(4) sends the SSO packet 0x825 (the launcher-password 0xC0E path is
//   left alone), and CConnection::Send fixes that packet's client type. With SsoTokenPassword and no token from the
//   server, m_loginErrorText (the token 0x825 sends) holds the typed password for that one packet.
// - SsoTokenPassword: rAthena's TC_RESULT supplies the literal "token" as the SSO token (TC_RESULT unknown2, error 0),
//   but logclif_parse_reqauth_sso compares that token to the account password, so login fails with "invalid password".
//   The LOGIN_ERROR_CONNECT_ACCOUNT_SERVER case of ReceiveLoginErrorDetail/ReceiveLoginError copies the token into
//   g_session.m_loginErrorText, which OnChangeState(LOGIN_STATE_CONNECT_ACCOUNT_SERVER) then broadcasts as the SSO
//   token. We hook both handlers and overwrite g_session.m_loginErrorText with CLoginMode::m_password (the plaintext
//   password typed in the login window) so the SSO login authenticates with the real password.
// - T (QuitPrompt): UIButton/UIStylingShopButton::OnLBtnUp: a Cancel button in mode state 2 asks
//   MSI_DO_YOU_REALLY_WANT_TO_QUIT and sends MM_QUIT on Yes instead of passing Cancel to its window.
// - API (ClientInfoApi.h): ClientInfo_LoginServer returns the login server address and port applied above, for
//   NetworkTweaks' Proxy mode.
#include "RoPlugin.h"
#include "ClientInfoApi.h"

#include "Client/Mode/CLoginMode.h"
#include "Client/Mode/CMode.h"
#include "Client/Mode/ModeMessage.h"
#include "Client/Mode/ModeMgr.h"
#include "Client/Session/Session.h"
#include "Contents/Configuration/ServiceConfiguration.h"
#include "Contents/Configuration/ServiceEnums.h"
#include "Contents/Tables/MessageTable.h"
#include "File/File.h"
#include "Network/Connection/Connection.h"
#include "Network/Packets/ExecutableDigestPacket.h"
#include "Network/Packets/PacketId.h"
#include "Resource/MSGSTRINGID.h"
#include "Resource/Xml/XmlNode.h"
#include "UI/Buttons/UIBmpTextButton.h"
#include "UI/Buttons/UIButton.h"
#include "UI/Login/UILoginWnd.h"
#include "UI/Lists/UIListBox.h"
#include "UI/Login/UISelectServerWnd.h"
#include "UI/StylingShop/UIStylingShopWnd.h"
#include "UI/Window/UIEnums.h"
#include "UI/Window/UIWindowMgr.h"
#include "UI/Window/WindowId.h"

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

extern bool g_clientInfoLoaded;
extern bool g_hideAccountList;
extern bool g_extendedSlot;
extern bool g_readFolder;

// Defined the same way as in LoginMode.cpp: these packet layouts aren't in any header.
#pragma pack(push, 1)
struct LoginErrorPacket {
  std::int16_t id;
  std::uint16_t length;
  int error;
  char text[1];
};

struct LoginErrorDetailPacket {
  std::int16_t id;
  std::uint16_t length;
  int error;
  char detail[20];
  char text[1];
};
#pragma pack(pop)

namespace {
  constexpr const char* kName = "ClientInfo";
  constexpr int kMaxServers = 8;
  constexpr int kSelectServerState = 6;
  constexpr int kAccountLoginState = 4;
  constexpr int kLoginWindowState = 3;
  constexpr int kQuitPromptState = 2;
  constexpr int kNoServiceType = -1;
  constexpr std::uint32_t kVersionFlag = 0x80000000u;
  std::uint32_t g_versionBits;
  std::string g_fixedServer;

  const RoHostApi* g_host;
  bool g_serverList;
  bool g_serverListFirst;
  bool g_cancelButton;
  bool g_versionFlag;
  bool g_ssoTokenPassword;
  bool g_alwaysSendLogin;
  bool g_ssoLogin;

  XmlDocument* g_document;
  XmlNode* g_root;
  std::string g_address;
  std::string g_port;
  std::string g_domain;
  bool g_hasAddress;
  bool g_hasPort;
  bool g_hasDomain;
  std::vector<std::string> g_balloons;
  bool g_listRequested;
  bool g_listShown;
  bool g_accountLogin;
  bool g_listOffered;
  bool g_tokenFilled;
  int g_hiddenServiceType = kNoServiceType;

  decltype(&InitializeServiceStrings) g_initializeServiceStrings;
  int (CLoginMode::*g_loginSendMsg)(int, int, int, int, int);
  void (CLoginMode::*g_onChangeState)(int);
  bool (CConnection::*g_connect)(const ConnectionEndpoint&);
  bool (CConnection::*g_send)(int, const void*);
  void (CLoginMode::*g_sendExecutableDigest)();
  void (CLoginMode::*g_receiveLoginError)(const struct LoginErrorPacket*);
  void (CLoginMode::*g_receiveLoginErrorDetail)(const struct LoginErrorDetailPacket*);
  void (UIButton::*g_buttonUp)(int, int);
  void (UIStylingShopButton::*g_stylingButtonUp)(int, int);

  const std::string* ChildText(XmlNode* node, const char* name) {
    XmlNode* child = node->FindChild(name);
    return child != nullptr ? &child->Text() : nullptr;
  }

  // Gravity's ReadClientInfo (0x00AD2A00) on <clientinfo>, without its error boxes for a missing or unknown
  // servicetype / servertype: a clientinfo.xml for a private server sets langtype per connection instead.
  void ReadClientInfoTags(XmlNode* clientInfo) {
    static const struct { const char* name; int type; } kServiceTypes[] = {
      {"korea", ServiceKorea},         {"america", ServiceAmerica},     {"japan", ServiceJapan},
      {"china", ServiceChina},         {"taiwan", ServiceTaiwan},       {"thai", ServiceThai},
      {"indonesia", ServiceIndonesia}, {"philippine", ServicePhilippine}, {"malaysia", ServiceMalaysia},
      {"singapore", ServiceSingapore}, {"germany", ServiceGermany},     {"india", ServiceIndia},
      {"brazil", ServiceBrazil},       {"australia", ServiceAustralia}, {"russia", ServiceRussia},
      {"vietnam", ServiceVietnam},     {"chile", ServiceChile},         {"france", ServiceFrance},
      {"uae", ServiceUae},             {"eu", ServiceEu},
    };
    if (const std::string* service = ChildText(clientInfo, "servicetype")) {
      for (const auto& entry : kServiceTypes) {
        if (*service == entry.name) {
          g_serviceType = entry.type;
          break;
        }
      }
    }
    if (const std::string* server = ChildText(clientInfo, "servertype")) {
      if (*server == "primary") {
        g_serviceMode = g_serviceMode == 13 ? 13 : ServerPrimary;
      } else if (*server == "sakray") {
        g_serviceMode = ServerSakray;
      } else if (*server == "local") {
        g_serviceMode = ServerLocal;
      } else if (*server == "pk") {
        g_serviceMode = ServerPk;
      }
    }
    g_hideAccountList = g_hideAccountList || clientInfo->FindChild("hideaccountlist") != nullptr;
    g_extendedSlot = g_extendedSlot || clientInfo->FindChild("extendedslot") != nullptr;
    g_readFolder = g_readFolder || clientInfo->FindChild("readfolder") != nullptr;
    if (XmlNode* loading = clientInfo->FindChild("loading")) {
      for (XmlNode* image = loading->FindChild("image"); image != nullptr; image = image->FindSibling("image")) {
        g_loadingScreens.push_back("유저인터페이스\\" + image->Text());
      }
    }
    if (const std::string* homepage = ChildText(clientInfo, "viewhomepage")) {
      sprintf_s(g_homepageUrl, sizeof(g_homepageUrl), "%s", homepage->c_str());
    }
    g_clientInfoLoaded = true;
  }

  XmlNode* Connection(int index) {
    if (g_root == nullptr) {
      return nullptr;
    }
    XmlNode* connection = g_root->FindChild("connection");
    for (; connection != nullptr && index > 0; --index) {
      connection = connection->FindSibling("connection");
    }
    return connection;
  }

  int ConnectionCount() {
    int count = 0;
    for (XmlNode* connection = Connection(0); connection != nullptr; connection = connection->FindSibling("connection")) {
      ++count;
    }
    return count;
  }

  void ReadIds(XmlNode* list, std::vector<int>& output) {
    output.clear();
    for (XmlNode* admin = list->FindChild("admin"); admin != nullptr; admin = admin->FindSibling("admin")) {
      output.push_back(std::atoi(admin->Text().c_str()));
    }
  }

  bool ReadText(XmlNode* connection, const char* name, std::string& output) {
    const std::string* text = ChildText(connection, name);
    if (text == nullptr) {
      return false;
    }
    output = *text;
    return true;
  }

  void ApplyServiceType(XmlNode* connection) {
    if (const std::string* langtype = ChildText(connection, "langtype")) {
      g_serviceType = std::atoi(langtype->c_str());
    }
  }

  // The kit's ApplyClientInfo(index) for one <connection>, minus the service type (ApplyServiceType).
  void ApplyConnection(XmlNode* connection) {
    g_hasAddress = ReadText(connection, "address", g_address) || g_hasAddress;
    g_hasPort = ReadText(connection, "port", g_port) || g_hasPort;
    g_hasDomain = ReadText(connection, "domain", g_domain) || g_hasDomain;
    // Gravity's InitializeServiceConfiguration (run by InitializeServiceStrings) has filled both lists with kRO's
    // built-in IDs; the kit nopped that call, so only clientinfo.xml's lists may count: <aid> or none, and <yellow>,
    // else the admin list (IsMonsterJob picks the GM sprite, IsAdminAccount the GM menus).
    g_adminAccountIds.clear();
    g_monsterJobs.clear();
    if (XmlNode* aid = connection->FindChild("aid")) {
      ReadIds(aid, g_adminAccountIds);
    }
    if (XmlNode* yellow = connection->FindChild("yellow")) {
      ReadIds(yellow, g_monsterJobs);
    }
    if (g_monsterJobs.empty()) {
      g_monsterJobs.assign(g_adminAccountIds.begin(), g_adminAccountIds.end());
    }
    if (XmlNode* loading = connection->FindChild("loading")) {
      g_loadingScreens.clear();
      for (XmlNode* image = loading->FindChild("image"); image != nullptr; image = image->FindSibling("image")) {
        if (image->Text().empty()) {
          break;
        }
        g_loadingScreens.push_back(std::string("유저인터페이스\\") + image->Text());
      }
    }
    if (g_loadingScreens.empty()) {
      g_loadingScreens.push_back(std::string("유저인터페이스\\loading00.jpg"));
    }
    if (g_versionFlag) {
      g_serviceFlag07 = static_cast<int>(kVersionFlag | g_versionBits);
    } else if (const std::string* langtype = ChildText(connection, "langtype")) {
      g_serviceFlag07 = std::atoi(langtype->c_str());
    }
  }

  void LoadDocument() {
    CFile file;
    if (!file.Open("clientinfo.xml", 0, true, false)) {
      return;
    }
    g_document = new XmlDocument();
    const char* data = static_cast<const char*>(file.GetData());
    g_document->Parse(data, data + file.GetSize());
    file.Close();
    g_root = g_document->FindChild("clientinfo");
  }

  void InitializeServiceStringsDetour(char* protection) {
    if (g_document == nullptr) {
      LoadDocument();
    }
    XmlNode* connection = Connection(0);
    if (g_root != nullptr) {
      ReadClientInfoTags(g_root);
      if (connection != nullptr) {
        ApplyServiceType(connection);
      }
    }
    g_initializeServiceStrings(protection);
    if (connection != nullptr) {
      ApplyConnection(connection);
    } else if (g_versionFlag) {
      g_serviceFlag07 = static_cast<int>(kVersionFlag | g_versionBits);
    }
    g_host->Log("%s: %s, langtype %d, address %s:%s, %u admin account(s), %u yellow-list account(s)", kName,
                g_root == nullptr ? "no clientinfo.xml" : "clientinfo.xml read", g_serviceType,
                g_hasAddress ? g_address.c_str() : "(game's)", g_hasPort ? g_port.c_str() : "(game's)",
                static_cast<unsigned>(g_adminAccountIds.size()), static_cast<unsigned>(g_monsterJobs.size()));
  }

  // Copies `text` without ^RRGGBB colour codes, at most capacity - 1 characters.
  void CopyWithoutColors(const std::string& text, char* output, std::size_t capacity) {
    std::size_t used = 0;
    for (std::size_t index = 0; index < text.size() && used + 1 < capacity; ++index) {
      if (text[index] == '^' && text.size() - index > 6) {
        index += 6;
        continue;
      }
      output[used++] = text[index];
    }
    output[used] = '\0';
  }

  // Dotted quad in the in-memory order of ServerAddress::ip (first octet in the low byte); 0 if malformed.
  std::uint32_t ParseAddress(const std::string& text) {
    std::uint32_t address = 0;
    unsigned int octet = 0;
    int dots = 0;
    for (const char c : text) {
      if (c == '.') {
        if (++dots > 3) {
          return 0;
        }
        address |= octet << (8 * (dots - 1));
        octet = 0;
      } else if (c < '0' || c > '9' || (octet = octet * 10 + (c - '0')) > 0xFF) {
        return 0;
      }
    }
    return dots == 3 ? address | (octet << 24) : 0;
  }

  int FillServerList(CLoginMode* mode) {
    g_balloons.clear();
    int count = 0;
    for (XmlNode* connection = Connection(0); connection != nullptr && count < kMaxServers;
         connection = connection->FindSibling("connection"), ++count) {
      ServerAddress2& server = mode->serverList[count];
      std::memset(&server, 0, sizeof(server));
      const std::string* address = ChildText(connection, "address");
      const std::string* display = ChildText(connection, "display");
      if (address != nullptr) {
        server.address.ip = ParseAddress(*address);
      }
      if (const std::string* port = ChildText(connection, "port")) {
        server.address.port = static_cast<std::int16_t>(std::atoi(port->c_str()));
      }
      server.address.userCount = 4;
      if (const std::string* name = display != nullptr ? display : address) {
        CopyWithoutColors(*name, server.address.name, sizeof(server.address.name));
        CopyWithoutColors(*name, server.domain, sizeof(server.domain));
      }
      const std::string* balloon = ChildText(connection, "balloon");
      g_balloons.push_back(balloon != nullptr ? *balloon : std::string());
    }
    mode->serverCount = count;
    mode->selectedServer = count != 0 ? 0 : -1;
    return count;
  }

  void (UILoginWnd::*g_loginWndOnCreate)(int, int);

  void RestoreServiceType() {
    if (g_hiddenServiceType != kNoServiceType) {
      g_serviceType = g_hiddenServiceType;
      g_hiddenServiceType = kNoServiceType;
    }
  }

  struct LoginModeHook : CLoginMode {
    int SendMsgDetour(int event, int argument1, int argument2, int argument3, int argument4) {
      if (event == LMM_SET_STATE_GET_EMAIL_ADDRESS && argument1 == LOGIN_STATE_CONNECT_AGENCY && (g_hasAddress || !g_fixedServer.empty())) {
        argument1 = LOGIN_STATE_CONNECT_ACCOUNT_SERVER;
      }
      if (g_serverList || g_serverListFirst || g_cancelButton) {
        if (event == LMM_GOTOSELECTACCOUNT && argument2 != 201 && ConnectionCount() >= 2) {
          g_listRequested = true;
          this->pendingCursorType = kSelectServerState;
          return 0;
        }
        if (event == LMM_SELECTSVR && g_listShown && argument1 >= 0) {
          g_listShown = false;
          this->selectedServer = argument1;
          if (XmlNode* connection = Connection(argument1)) {
            ApplyServiceType(connection);
            ApplyConnection(connection);
          }
          this->pendingCursorType = kLoginWindowState;
          return 0;
        }
      }
      return (this->*g_loginSendMsg)(event, argument1, argument2, argument3, argument4);
    }

    void OnChangeStateDetour(int value) {
      if (value == kLoginWindowState && g_serverListFirst && !g_listOffered && !g_hideAccountList &&
          !g_session.m_launchPassCommandLine && ConnectionCount() >= 2) {
        g_listOffered = true;
        g_listRequested = true;
        value = kSelectServerState;
        this->cursorType = value;
      }
      g_listShown = value == kSelectServerState &&
                    (g_listRequested || (g_serverList && (this->serverCount < 1 || this->serverCount > kMaxServers))) &&
                    FillServerList(this) != 0;
      g_listRequested = false;
      g_accountLogin = value == kAccountLoginState;
      (this->*g_onChangeState)(value);
      g_accountLogin = false;
      RestoreServiceType();
      if (g_tokenFilled) {
        g_tokenFilled = false;
        std::memset(g_session.m_loginErrorText, 0, sizeof(g_session.m_loginErrorText));
      }
      if (!g_listShown) {
        return;
      }
      auto* window = static_cast<UISelectServerWnd*>(g_windowMgr.LookupWindow(WID_SELECTSERVERWND));
      if (window != nullptr && window->m_serverList != nullptr) {
        window->m_serverList->balloonTexts.assign(g_balloons.begin(), g_balloons.end());
      }
    }

    // AlwaysSendLogin hides service types 0, 12 and 18 (-1 takes the 0x64 branch); SsoLogin shows every other type as
    // 0 (the 0x825 branch unless the launcher passed a password). SendDetour restores the type.
    void SendExecutableDigestDetour() {
      (this->*g_sendExecutableDigest)();
      if (!g_accountLogin) {
        return;
      }
      const bool ssoType = g_serviceType == ServiceKorea || g_serviceType == ServiceBrazil || g_serviceType == ServiceFrance;
      if (!g_ssoLogin) {
        if (ssoType) {
          g_hiddenServiceType = g_serviceType;
          g_serviceType = kNoServiceType;
        }
        return;
      }
      if (g_session.m_launchPassCommandLine) {
        return;
      }
      if (!ssoType) {
        g_hiddenServiceType = g_serviceType;
        g_serviceType = ServiceKorea;
      }
      // 0x825 sends m_loginErrorText as the token; without one from the server, the typed password stands in for it.
      if (g_ssoTokenPassword && g_session.m_loginErrorText[0] == '\0') {
        std::strncpy(g_session.m_loginErrorText, this->m_password, sizeof(g_session.m_loginErrorText) - 1);
        g_tokenFilled = true;
      }
    }

    // SsoTokenPassword: after LOGIN_ERROR_CONNECT_ACCOUNT_SERVER writes the poinchy SSO token into
    // g_session.m_loginErrorText, replace it with the password the player typed (rAthena compares that token to the
    // account password). Only act when we're still in the account-login state; other states (OTP retries, etc.) keep
    // the server's token so it can validate the code.
    void FixSsoTokenIfLoginState(const int error, const int state) {
      if (!g_ssoTokenPassword || !g_accountLogin || state != kAccountLoginState || error != LOGIN_ERROR_CONNECT_ACCOUNT_SERVER) {
        return;
      }
      // m_password is always NUL-terminated within m_password[0x40]; m_loginErrorText has room for 500 bytes.
      std::strncpy(g_session.m_loginErrorText, this->m_password, sizeof(g_session.m_loginErrorText) - 1);
      g_session.m_loginErrorText[sizeof(g_session.m_loginErrorText) - 1] = '\0';
    }

    void ReceiveLoginErrorDetour(const LoginErrorPacket* packet) {
      (this->*g_receiveLoginError)(packet);
      this->FixSsoTokenIfLoginState(packet->error, this->pendingCursorType);
    }

    void ReceiveLoginErrorDetailDetour(const LoginErrorDetailPacket* packet) {
      (this->*g_receiveLoginErrorDetail)(packet);
      this->FixSsoTokenIfLoginState(packet->error, this->pendingCursorType);
    }
  };

  struct ConnectionHook : CConnection {
    bool ConnectDetour(const ConnectionEndpoint& endpoint) {
      if (!g_fixedServer.empty()) {
        // The host is forced for every server; the port only for the account server: the character and map servers
        // keep the port the server sends (they listen on their own ports).
        ConnectionEndpoint fixed = endpoint;
        const std::size_t colon = g_fixedServer.rfind(':');
        const std::string hostName = g_fixedServer.substr(0, colon);
        std::strncpy(fixed.address, hostName.c_str(), sizeof(fixed.address) - 1);
        fixed.address[sizeof(fixed.address) - 1] = '\0';
        if (g_accountLogin) {
          fixed.port = std::atoi(g_fixedServer.c_str() + colon + 1);
        }
        const std::string target = hostName + ":" + std::to_string(fixed.port);
        std::strncpy(fixed.overrideAddress, target.c_str(), sizeof(fixed.overrideAddress) - 1);
        fixed.overrideAddress[sizeof(fixed.overrideAddress) - 1] = '\0';
        return (this->*g_connect)(fixed);
      }
      if (!g_accountLogin || !g_hasAddress) {
        return (this->*g_connect)(endpoint);
      }
      ConnectionEndpoint redirected = endpoint;
      std::strncpy(redirected.address, g_address.c_str(), sizeof(redirected.address) - 1);
      redirected.address[sizeof(redirected.address) - 1] = '\0';
      const std::string& host = g_hasDomain ? g_domain : g_address;
      if (g_hasPort) {
        redirected.port = std::atoi(g_port.c_str());
      }
      // A host that already names its port (a <domain> of "name:port") is kept as is.
      const std::string target = host.find(':') == std::string::npos ? host + ":" + std::to_string(redirected.port) : host;
      std::strncpy(redirected.overrideAddress, target.c_str(), sizeof(redirected.overrideAddress) - 1);
      redirected.overrideAddress[sizeof(redirected.overrideAddress) - 1] = '\0';
      return (this->*g_connect)(redirected);
    }

    // The hidden login packet (0x64 or 0x825) gets the client type of the real service type.
    bool SendDetour(int bytes, const void* data) {
      if (g_hiddenServiceType == kNoServiceType || bytes < 2) {
        return (this->*g_send)(bytes, data);
      }
      const std::int16_t id = *static_cast<const std::int16_t*>(data);
      const int offset = id == ID_CA_LOGIN ? 0x36 : id == ID_CA_SSO_LOGIN_REQ ? 8 : 0;
      unsigned char packet[0x5C + 500];
      if (offset == 0 || bytes <= offset || bytes > static_cast<int>(sizeof(packet))) {
        return (this->*g_send)(bytes, data);
      }
      std::memcpy(packet, data, bytes);
      RestoreServiceType();
      packet[offset] = static_cast<unsigned char>(GetClientType());
      return (this->*g_send)(bytes, packet);
    }
  };

  // LoginCancelButton: a Cancel button (ID_CANCEL, sent to UILoginWnd::SendMsg as UM_COMMAND) third in the bottom row,
  // after "Opening" (13, 104) and "Make account" (87, 104), drawn with the Make account bitmaps.
  struct LoginWndHook : UILoginWnd {
    void OnCreateDetour(int width, int height) {
      (this->*g_loginWndOnCreate)(width, height);
      if (ConnectionCount() < 2) {
        return;
      }
      UIBmpTextButton* button = new UIBmpTextButton();
      button->SetBitmap("유저인터페이스\\login_interface\\bt_join_normal.bmp", 0, 0);
      button->SetBitmap("유저인터페이스\\login_interface\\bt_join_over.bmp", 1, 0);
      button->SetBitmap("유저인터페이스\\login_interface\\bt_join_press.bmp", 2, 0);
      button->SetSize(button->BitmapWidth(), button->BitmapHeight() + 2);
      button->Move(161, 104);
      button->SetId(ID_CANCEL);
      button->SetText(LookupMessage(MSI_CANCEL));
      for (int state = 0; state < 3; ++state) {
        button->AddTextStyle(state, 12, 0x313131, 1, 1, -1000, -1000);
      }
      this->AddChild(button);
    }
  };

  // The kit's quit prompt; true when it handled the click (the caller then skips the original).
  bool QuitPrompt(UIWindow* button, int x, int y) {
    if (g_windowMgr.Capture() != button || x < 0 || x >= button->geometry.width || y < 0 || y >= button->geometry.height ||
        button->parent == nullptr || button->geometry.id != ID_CANCEL || g_modeMgr.currentMode == nullptr ||
        g_modeMgr.currentMode->cursorType != kQuitPromptState || g_windowMgr.WindowPolicy(3, button->parent->geometry.id) == 0) {
      return false;
    }
    if (g_windowMgr.Confirm(LookupMessage(MSI_DO_YOU_REALLY_WANT_TO_QUIT), 2, true, false, 0, "Message", 280, 120, 0) == ID_YES) {
      g_modeMgr.currentMode->SendMsg(MM_QUIT, 0, 0, 0, 0);
    }
    button->Invalidate();
    g_windowMgr.ReleaseCapture();
    return true;
  }

  struct ButtonHook : UIButton {
    void OnLBtnUpDetour(int x, int y) {
      if (this->m_disabled == 0 && QuitPrompt(this, x, y)) {
        this->geometry.state = 1;
        return;
      }
      (this->*g_buttonUp)(x, y);
    }
  };

  struct StylingButtonHook : UIStylingShopButton {
    void OnLBtnUpDetour(int x, int y) {
      if (this->m_disabled == 0 && QuitPrompt(this, x, y)) {
        this->geometry.state = 2;
        return;
      }
      (this->*g_stylingButtonUp)(x, y);
    }
  };
}

CLIENTINFO_API bool ClientInfo_LoginServer(char* address, int size, int* port) {
  if (!g_hasAddress || address == nullptr || size <= 0) {
    return false;
  }
  strncpy_s(address, size, g_address.c_str(), _TRUNCATE);
  if (port != nullptr) {
    *port = g_hasPort ? std::atoi(g_port.c_str()) : 0;
  }
  return true;
}

RO_PLUGIN_EXPORT bool RoPlugin_Init(const RoHostApi* host) {
  g_host = host;
  if (host->version < 6) {
    host->Log("%s: needs RoPluginHost API 6 for settings, found %u", kName, host->version);
    return false;
  }
  g_serverList = host->SettingBool(kName, "ServerList");
  g_serverListFirst = host->SettingBool(kName, "ServerListFirst");
  g_cancelButton = host->SettingBool(kName, "LoginCancelButton");
  g_versionFlag = host->SettingBool(kName, "LoginVersionFlag");
  {
    const std::string bits = host->SettingString(kName, "VersionCashShopBits");
    g_versionBits = bits == "Extended" ? 1u : bits == "OldExtended" ? 2u : bits == "Both" ? 3u : 0u;
  }
  if (const char* fixed = host->SettingString(kName, "FixedServer"); fixed != nullptr && fixed[0] != '\0') {
    const char* colon = std::strrchr(fixed, ':');
    if (colon == nullptr || colon == fixed || std::atoi(colon + 1) <= 0 || std::atoi(colon + 1) > 65535) {
      host->Log("%s: FixedServer \"%s\" is not host:port, ignored", kName, fixed);
    } else {
      g_fixedServer = fixed;
      host->Log("%s: every connection goes to %s", kName, fixed);
    }
  }
  g_ssoLogin = host->SettingBool(kName, "SsoLogin");
  // SsoLogin is the reverse of AlwaysSendLogin and wins when both are on.
  const bool alwaysSendLogin = host->SettingBool(kName, "AlwaysSendLogin") && !g_ssoLogin;
  g_ssoTokenPassword = host->SettingBool(kName, "SsoTokenPassword");
  const bool quitPrompt = host->SettingBool(kName, "QuitPrompt");

  if (!ro::Hook(host, &InitializeServiceStrings, &InitializeServiceStringsDetour, g_initializeServiceStrings, kName) ||
      !ro::HookVirtual<&CLoginMode::SendMsg>(host, &LoginModeHook::SendMsgDetour, g_loginSendMsg, kName) ||
      !ro::HookVirtual<&CLoginMode::OnChangeState>(host, &LoginModeHook::OnChangeStateDetour, g_onChangeState, kName) ||
      !ro::HookVirtual<&CConnection::Connect>(host, &ConnectionHook::ConnectDetour, g_connect, kName)) {
    return false;
  }
  if ((alwaysSendLogin || g_ssoLogin) &&
      (!ro::Hook(host, &CLoginMode::SendExecutableDigest, &LoginModeHook::SendExecutableDigestDetour, g_sendExecutableDigest, kName) ||
       !ro::Hook(host, &CConnection::Send, &ConnectionHook::SendDetour, g_send, kName))) {
    return false;
  }
  if (g_ssoTokenPassword &&
      (!ro::Hook(host, &CLoginMode::ReceiveLoginError, &LoginModeHook::ReceiveLoginErrorDetour, g_receiveLoginError, kName) ||
       !ro::Hook(host, &CLoginMode::ReceiveLoginErrorDetail, &LoginModeHook::ReceiveLoginErrorDetailDetour, g_receiveLoginErrorDetail, kName))) {
    return false;
  }
  if (g_cancelButton &&
      !ro::HookVirtual<&UILoginWnd::OnCreate>(host, &LoginWndHook::OnCreateDetour, g_loginWndOnCreate, kName)) {
    return false;
  }
  if (quitPrompt) {
    if (!ro::HookVirtual<&UIButton::OnLBtnUp>(host, &ButtonHook::OnLBtnUpDetour, g_buttonUp, kName) ||
        !ro::HookVirtual<&UIStylingShopButton::OnLBtnUp>(host, &StylingButtonHook::OnLBtnUpDetour, g_stylingButtonUp, kName)) {
      return false;
    }
  }
  return true;
}
