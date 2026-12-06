// Connection tweaks, each hook installed only for its setting:
// - NoNagle / Proxy: CConnection::Connect (virtual, hooked by name; every login/char/map connection goes through it).
//   NoNagle sets TCP_NODELAY on m_socket after a successful original. Proxy rewrites every endpoint to the login
//   server's address: the port the original would use (the override's ":port" if it has one, else endpoint.port) is
//   kept and the override host cleared, like WARP's patch of the sin_addr handed to connect(). The login server is
//   asked from ClientInfo_LoginServer on every connect, so it follows the server list pick. This detour is hooked
//   after ClientInfo's (dependency) and so runs before it: during the account login ClientInfo rewrites the endpoint
//   again to the same server, with its domain and port. Remembering the first connected address instead would keep
//   the first server after another one is picked from the list. Without a clientinfo.xml address, the IPv4 address
//   of the first successful connection (the game's own login server) is used.
// - SendMD5Hash: SendExecutableDigest is replaced by a version without the service-type gate and without the
//   hardcoded digests, so packet 0x204 always carries the MD5 of the running exe.
// - PacketKeys: CConnection::Send XORs every packet id with CReassemblyPacketImpl::Notify(0), the high bits of an LCG
//   (seed = seed * multiplier + increment). The login and game modes reset it with Notify(1)/Notify(2), which in this
//   client zero all three, so ids go out unchanged. After a reset the detour loads the three keys instead (seed,
//   multiplier, increment: the server's packet_keys order), as older clients' InitKeys did (WARP CustomEncKeys).
#include "RoPlugin.h"
#include "ClientInfoApi.h"

#include "Client/Application/Launcher.h"
#include "Client/Mode/CLoginMode.h"
#include "Network/Connection/Connection.h"
#include "Network/Packets/ExecutableDigestPacket.h"
#include "Network/Packets/PacketId.h"
#include "Security/ReassemblyPacketMgr.h"
#include "Utility/Hash/Md5State.h"

#include <winsock2.h>
#include <windows.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace {
  constexpr const char* kName = "NetworkTweaks";

  bool g_noNagle;
  bool g_proxy;
  in_addr g_firstAddress;  // S_addr 0 until the first successful connection

  bool (CConnection::*g_connect)(const ConnectionEndpoint&);
  void (CLoginMode::*g_sendExecutableDigest)();

  int EndpointPort(const ConnectionEndpoint& endpoint) {
    if (const char* colon = std::strrchr(endpoint.overrideAddress, ':')) {
      return std::atoi(colon + 1);
    }
    return endpoint.port;
  }

  struct ConnectionHook : CConnection {
    bool ConnectDetour(const ConnectionEndpoint& endpoint) {
      const ConnectionEndpoint* target = &endpoint;
      ConnectionEndpoint redirected;
      if (g_proxy) {
        redirected = endpoint;
        if (ClientInfo_LoginServer(redirected.address, sizeof(redirected.address), nullptr) ||
            (g_firstAddress.S_un.S_addr != 0 &&
             strncpy_s(redirected.address, inet_ntoa(g_firstAddress), _TRUNCATE) == 0)) {
          redirected.port = EndpointPort(endpoint);
          redirected.overrideAddress[0] = '\0';
          target = &redirected;
        }
      }
      if (!(this->*g_connect)(*target)) {
        return false;
      }
      if (g_proxy && g_firstAddress.S_un.S_addr == 0) {
        g_firstAddress = this->m_address.sin_addr;
      }
      if (g_noNagle) {
        const BOOL noDelay = TRUE;
        setsockopt(this->m_socket, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&noDelay), sizeof(noDelay));
      }
      return true;
    }
  };

#pragma pack(push, 1)
  struct ExecutableDigestPacket {
    std::int16_t id;
    unsigned char digest[16];
  };
#pragma pack(pop)
  static_assert(sizeof(ExecutableDigestPacket) == 18);

  struct LoginModeHook : CLoginMode {
    void SendExecutableDigestDetour();
  };

  void LoginModeHook::SendExecutableDigestDetour() {
    char filename[MAX_PATH];
    GetModuleFileNameA(g_instance, filename, MAX_PATH);
    FILE* file = std::fopen(filename, "rb");
    if (!file) {
      return;
    }
    MD5State md5;
    md5.Init();
    unsigned char buffer[4096];
    for (std::size_t bytes; (bytes = std::fread(buffer, 1, sizeof(buffer), file)) != 0;) {
      md5.Append(buffer, static_cast<int>(bytes));
    }
    std::fclose(file);

    ExecutableDigestPacket packet;
    packet.id = ID_CA_EXE_HASHCHECK;
    md5.Finish(packet.digest);
    GetRagConnection().Send(GetRagConnection().GetPacketSize(packet.id), &packet);
  }

  unsigned int g_keys[3];
  int (CReassemblyPacketImpl::*g_notify)(int);

  struct ReassemblyHook : CReassemblyPacketImpl {
    int NotifyDetour(int event) {
      const int result = (this->*g_notify)(event);
      if (event != 0) {
        this->m_seed = g_keys[0];
        this->m_multiplier = g_keys[1];
        this->m_increment = g_keys[2];
      }
      return result;
    }
  };

  // "seed, multiplier, increment" in hex (0x optional); false unless exactly three values.
  bool ParseKeys(const char* text) {
    const char* cursor = text;
    for (unsigned int& key : g_keys) {
      while (*cursor == ' ' || *cursor == ',') {
        ++cursor;
      }
      char* end = nullptr;
      key = static_cast<unsigned int>(std::strtoul(cursor, &end, 16));
      if (end == cursor) {
        return false;
      }
      cursor = end;
    }
    while (*cursor == ' ') {
      ++cursor;
    }
    return *cursor == '\0';
  }
}

RO_PLUGIN_EXPORT bool RoPlugin_Init(const RoHostApi* host) {
  if (host->version < 6) {
    host->Log("%s: needs RoPluginHost API 6 for settings, found %u", kName, host->version);
    return false;
  }
  g_noNagle = host->SettingBool(kName, "NoNagle");
  g_proxy = host->SettingBool(kName, "Proxy");
  const bool sendMd5Hash = host->SettingBool(kName, "SendMD5Hash");
  const char* keys = host->SettingString(kName, "PacketKeys");
  bool packetKeys = false;
  if (keys != nullptr && keys[0] != '\0') {
    packetKeys = ParseKeys(keys);
    if (packetKeys) {
      host->Log("%s: packet keys %08X %08X %08X", kName, g_keys[0], g_keys[1], g_keys[2]);
    } else {
      host->Log("%s: PacketKeys \"%s\" is not three hex numbers, ignored", kName, keys);
    }
  }
  if (!g_noNagle && !g_proxy && !sendMd5Hash && !packetKeys) {
    host->Log("%s: NoNagle, Proxy, SendMD5Hash and PacketKeys are all off, nothing to do", kName);
    return true;
  }
  return (!(g_noNagle || g_proxy) ||
          ro::HookVirtual<&CConnection::Connect>(host, &ConnectionHook::ConnectDetour, g_connect, kName)) &&
         (!sendMd5Hash || ro::Hook(host, &CLoginMode::SendExecutableDigest, &LoginModeHook::SendExecutableDigestDetour, g_sendExecutableDigest, kName)) &&
         (!packetKeys || ro::Hook(host, &CReassemblyPacketImpl::Notify, &ReassemblyHook::NotifyDetour, g_notify, kName));
}
