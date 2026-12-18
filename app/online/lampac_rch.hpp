#pragma once

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace online
{

struct LampacRchChallenge
{
    bool isRch = false;
    std::string nwsUrl;
};

struct RchClientCommand
{
    std::string rchId;
    std::string url;
    bool hasData = false;
    std::string data;
    std::vector<std::pair<std::string, std::string>> headers;
    bool returnHeaders = false;
};

enum class WsDecodeStatus
{
    NeedMore,
    Frame,
    Error,
};

struct WsFrame
{
    bool fin        = true;
    uint8_t opcode  = 0;
    std::string payload;
};

// Pure helpers (compiled in both full builds and -DONLINE_NO_UI unit tests).
LampacRchChallenge parseLampacRchChallenge(const std::string& body);

bool parseNwsMessage(const std::string& text,
                     std::string& methodOut,
                     std::vector<std::string>& rawArgsOut);

bool parseRchClientCommand(const std::vector<std::string>& rawArgs,
                           RchClientCommand& out);

std::string buildRchRegistryMessage(const std::string& host);

std::string buildRchHeadersEnvelope(
    const std::string& body,
    const std::vector<std::pair<std::string, std::string>>& respHeaders,
    const std::string& currentUrl);

bool isSafeRchFetchUrl(const std::string& targetUrl,
                       const std::string& serverBaseUrl);

std::string wsBuildUpgradeRequest(const std::string& hostHeader,
                                  const std::string& pathAndQuery,
                                  const std::string& secKeyB64);

bool wsParseUpgradeResponse(std::string& rxBuf, bool& okOut);

std::string wsEncodeFrame(uint8_t opcode,
                          const std::string& payload,
                          const uint8_t maskKey[4]);

WsDecodeStatus wsTryDecodeFrame(std::string& rxBuf, WsFrame& out);

// Runtime RCH session manager.
std::string currentLampacRchId(const std::string& baseUrl);

bool ensureLampacRchConnected(const std::string& baseUrl,
                              const std::string& nwsUrl,
                              std::string& connectionIdOut,
                              std::string& errOut);

void abortLampacRch();
void shutdownLampacRch();

} // namespace online
