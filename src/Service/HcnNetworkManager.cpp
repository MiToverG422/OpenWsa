#include <winsock2.h>
#include <ws2tcpip.h>
#include <fwpmu.h>
#include "HcnNetworkManager.h"
#include "HcsJsonBuilder.h"

#include <Objbase.h>
#include <cwctype>
#include <vector>

#pragma comment(lib, "fwpuclnt.lib")
#pragma comment(lib, "ws2_32.lib")

namespace openwsa::service {

namespace {

template <typename Fn>
bool ResolveHcnProc(HMODULE mod, const char* name, Fn& out, uint32_t& count) noexcept {
    out = reinterpret_cast<Fn>(GetProcAddress(mod, name));
    if (out != nullptr) {
        ++count;
        return true;
    }
    return false;
}

void CoFreeStr(PWSTR& ptr) noexcept {
    if (ptr) {
        CoTaskMemFree(ptr);
        ptr = nullptr;
    }
}

bool TryParseGuid(const std::wstring& text, GUID& out) noexcept {
    std::wstring braced = text;
    if (braced.empty()) {
        return false;
    }
    if (braced.front() != L'{') {
        braced = L"{" + braced + L"}";
    }
    return SUCCEEDED(CLSIDFromString(braced.c_str(), &out));
}

// Extracts a top-level (depth == 1) JSON string property value for `"key":"value"` (case-insensitive).
// Prevents nested objects (e.g. "Extensions":[{"Name":"Microsoft Azure VFP ..."}]) from shadowing top-level "Name".
std::wstring ExtractTopLevelJsonStringField(const std::wstring& json, const wchar_t* key) {
    int depth = 0;
    size_t i = 0;
    const size_t keyLen = std::wcslen(key);
    while (i < json.size()) {
        const wchar_t ch = json[i];
        if (ch == L'{' || ch == L'[') {
            ++depth;
            ++i;
            continue;
        }
        if (ch == L'}' || ch == L']') {
            if (depth > 0) --depth;
            ++i;
            continue;
        }
        if (ch == L'"') {
            const size_t start = ++i;
            std::wstring str;
            while (i < json.size()) {
                const wchar_t sc = json[i++];
                if (sc == L'\\' && i < json.size()) {
                    str.push_back(json[i++]);
                    continue;
                }
                if (sc == L'"') break;
                str.push_back(sc);
            }
            (void)start;
            // Check if this string is a property key at depth == 1
            size_t p = i;
            while (p < json.size() && iswspace(json[p])) ++p;
            if (depth == 1 && p < json.size() && json[p] == L':') {
                bool keyMatch = (str.size() == keyLen);
                for (size_t k = 0; keyMatch && k < keyLen; ++k) {
                    if (towlower(str[k]) != towlower(key[k])) keyMatch = false;
                }
                ++p;
                while (p < json.size() && iswspace(json[p])) ++p;
                if (keyMatch && p < json.size() && json[p] == L'"') {
                    ++p;
                    std::wstring val;
                    while (p < json.size()) {
                        const wchar_t vc = json[p++];
                        if (vc == L'\\' && p < json.size()) {
                            val.push_back(json[p++]);
                            continue;
                        }
                        if (vc == L'"') return val;
                        val.push_back(vc);
                    }
                    return {};
                }
                i = p;
            }
            continue;
        }
        ++i;
    }
    return {};
}

// Extracts JSON string property value for `"key":"value"` or first string inside `"key":["value",...]` (case-insensitive).
std::wstring ExtractJsonStringField(const std::wstring& json, const wchar_t* key) {
    const std::wstring needle = std::wstring(L"\"") + key + L"\"";
    size_t pos = 0;
    while (pos < json.size()) {
        // Case-insensitive search
        size_t found = std::wstring::npos;
        for (size_t i = pos; i + needle.size() <= json.size(); ++i) {
            bool match = true;
            for (size_t j = 0; j < needle.size(); ++j) {
                if (towlower(json[i + j]) != towlower(needle[j])) {
                    match = false;
                    break;
                }
            }
            if (match) {
                found = i;
                break;
            }
        }
        if (found == std::wstring::npos) {
            return {};
        }
        size_t p = found + needle.size();
        while (p < json.size() && iswspace(json[p])) ++p;
        if (p >= json.size() || json[p] != L':') {
            pos = found + needle.size();
            continue;
        }
        ++p;
        while (p < json.size() && iswspace(json[p])) ++p;
        if (p < json.size() && json[p] == L'[') {
            ++p;
            while (p < json.size() && iswspace(json[p])) ++p;
        }
        if (p >= json.size() || json[p] != L'"') {
            pos = p;
            continue;
        }
        ++p;
        std::wstring val;
        while (p < json.size()) {
            const wchar_t ch = json[p++];
            if (ch == L'\\' && p < json.size()) {
                val.push_back(json[p++]);
                continue;
            }
            if (ch == L'"') {
                return val;
            }
            val.push_back(ch);
        }
        return {};
    }
    return {};
}

uint32_t ExtractJsonUintField(const std::wstring& json, const wchar_t* key, uint32_t fallback) {
    const std::wstring needle = std::wstring(L"\"") + key + L"\"";
    for (size_t i = 0; i + needle.size() <= json.size(); ++i) {
        bool match = true;
        for (size_t j = 0; j < needle.size(); ++j) {
            if (towlower(json[i + j]) != towlower(needle[j])) {
                match = false;
                break;
            }
        }
        if (!match) continue;
        size_t p = i + needle.size();
        while (p < json.size() && iswspace(json[p])) ++p;
        if (p >= json.size() || json[p] != L':') continue;
        ++p;
        while (p < json.size() && iswspace(json[p])) ++p;
        if (p < json.size() && iswdigit(json[p])) {
            uint32_t v = 0;
            while (p < json.size() && iswdigit(json[p])) {
                v = v * 10u + static_cast<uint32_t>(json[p] - L'0');
                ++p;
            }
            return v;
        }
    }
    return fallback;
}

std::vector<std::wstring> ExtractJsonStringArrayItems(const std::wstring& json) {
    std::vector<std::wstring> items;
    size_t i = 0;
    while (i < json.size()) {
        if (json[i] != L'"') {
            ++i;
            continue;
        }
        ++i;
        std::wstring s;
        while (i < json.size()) {
            const wchar_t ch = json[i++];
            if (ch == L'\\' && i < json.size()) {
                s.push_back(json[i++]);
                continue;
            }
            if (ch == L'"') {
                break;
            }
            s.push_back(ch);
        }
        if (!s.empty()) {
            items.push_back(std::move(s));
        }
    }
    return items;
}

int RankNetworkCandidate(const std::wstring& name, const std::wstring& type) {
    // Only reuse NAT networks with deterministic IPAM; do NOT pick ICS (Default Switch)
    // because ICS endpoints do not allocate static IPv4/Gateway in HcnCreateEndpoint.
    if (_wcsicmp(type.c_str(), L"NAT") != 0) {
        return -1;
    }
    if (_wcsicmp(name.c_str(), L"OpenWSA") == 0) return 100;
#ifdef OPENWSA_A17_NATIVE
    // The side-by-side package owns its NAT and must never select the A15 NAT.
    return -1;
#else
    if (_wcsicmp(name.c_str(), L"WSLCore") == 0) return 90;
    if (_wcsicmp(name.c_str(), L"WSL") == 0) return 80;
    return 50;
#endif
}

} // namespace

HcnNetworkManager::~HcnNetworkManager() {
    Unload();
}

HRESULT HcnNetworkManager::Initialize(std::wstring* errorDetail) {
    if (module_ != nullptr) {
        return S_OK;
    }

    HMODULE mod = LoadLibraryExW(L"computenetwork.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!mod) {
        mod = LoadLibraryW(L"computenetwork.dll");
    }
    if (!mod) {
        const DWORD err = GetLastError();
        if (errorDetail) {
            *errorDetail = L"Failed to load computenetwork.dll (err=" + std::to_wstring(err) + L")";
        }
        return HRESULT_FROM_WIN32(err);
    }

    ApiTable t{};
    uint32_t count = 0;
    const bool ok =
        ResolveHcnProc(mod, "HcnEnumerateNetworks", t.EnumerateNetworks, count) &&
        ResolveHcnProc(mod, "HcnCreateNetwork", t.CreateNetwork, count) &&
        ResolveHcnProc(mod, "HcnOpenNetwork", t.OpenNetwork, count) &&
        ResolveHcnProc(mod, "HcnQueryNetworkProperties", t.QueryNetworkProperties, count) &&
        ResolveHcnProc(mod, "HcnCloseNetwork", t.CloseNetwork, count) &&
        ResolveHcnProc(mod, "HcnCreateEndpoint", t.CreateEndpoint, count) &&
        ResolveHcnProc(mod, "HcnOpenEndpoint", t.OpenEndpoint, count) &&
        ResolveHcnProc(mod, "HcnQueryEndpointProperties", t.QueryEndpointProperties, count) &&
        ResolveHcnProc(mod, "HcnDeleteEndpoint", t.DeleteEndpoint, count) &&
        ResolveHcnProc(mod, "HcnCloseEndpoint", t.CloseEndpoint, count);

    if (!ok) {
        FreeLibrary(mod);
        if (errorDetail) {
            *errorDetail = L"Missing required HCN exports in computenetwork.dll (resolved=" +
                std::to_wstring(count) + L"/10)";
        }
        return HRESULT_FROM_WIN32(ERROR_PROC_NOT_FOUND);
    }

    module_ = mod;
    api_ = t;
    resolvedCount_ = count;
    return S_OK;
}

void HcnNetworkManager::Unload() noexcept {
    api_ = ApiTable{};
    resolvedCount_ = 0;
    if (module_) {
        FreeLibrary(module_);
        module_ = nullptr;
    }
}

HRESULT HcnNetworkManager::EnsureNatNetwork(
    GUID* outNetworkId,
    std::wstring* outNetworkName,
    std::wstring* errorDetail) const {
    if (!outNetworkId) {
        return E_POINTER;
    }
    if (!IsLoaded()) {
        return OLE_E_BLANK;
    }

    PWSTR networksJson = nullptr;
    PWSTR errRec = nullptr;
    HRESULT hr = api_.EnumerateNetworks(L"", &networksJson, &errRec);
    if (SUCCEEDED(hr) && networksJson) {
        const auto ids = ExtractJsonStringArrayItems(networksJson);
        int bestRank = -1;
        GUID bestId{};
        std::wstring bestName;

        for (const auto& idStr : ids) {
            GUID netGuid{};
            if (!TryParseGuid(idStr, netGuid)) {
                continue;
            }
            HCN_NETWORK netHandle = nullptr;
            PWSTR openErr = nullptr;
            if (SUCCEEDED(api_.OpenNetwork(netGuid, &netHandle, &openErr)) && netHandle) {
                PWSTR propsJson = nullptr;
                PWSTR queryErr = nullptr;
                if (SUCCEEDED(api_.QueryNetworkProperties(netHandle, L"", &propsJson, &queryErr)) && propsJson) {
                    const std::wstring props(propsJson);
                    const std::wstring name = ExtractTopLevelJsonStringField(props, L"Name");
                    const std::wstring type = ExtractTopLevelJsonStringField(props, L"Type");
                    const int rank = RankNetworkCandidate(name, type);
                    if (rank > bestRank) {
                        bestRank = rank;
                        bestId = netGuid;
                        bestName = name;
                    }
                }
                CoFreeStr(propsJson);
                CoFreeStr(queryErr);
                api_.CloseNetwork(netHandle);
            }
            CoFreeStr(openErr);
        }

        CoFreeStr(networksJson);
        CoFreeStr(errRec);

        if (bestRank >= 0) {
            *outNetworkId = bestId;
            if (outNetworkName) {
                *outNetworkName = bestName;
            }
            return S_OK;
        }
    } else {
        if (errorDetail && errRec) {
            *errorDetail = errRec;
        }
        CoFreeStr(networksJson);
        CoFreeStr(errRec);
        if (FAILED(hr)) {
            return hr;
        }
    }

    // Create dedicated OpenWSA NAT network when none exists
    GUID newNetId{};
    hr = CoCreateGuid(&newNetId);
    if (FAILED(hr)) {
        return hr;
    }

    const wchar_t* kCreateNatJson =
        L"{\"Name\":\"OpenWSA\",\"Type\":\"NAT\","
        L"\"Ipams\":[{\"Type\":\"Static\",\"Subnets\":[{\"IpAddressPrefix\":\"172.29.0.0/20\","
        L"\"Routes\":[{\"NextHop\":\"172.29.0.1\",\"DestinationPrefix\":\"0.0.0.0/0\"}]}]}],"
        L"\"SchemaVersion\":{\"Major\":2,\"Minor\":0}}";

    HCN_NETWORK created = nullptr;
    PWSTR createErr = nullptr;
    hr = api_.CreateNetwork(newNetId, kCreateNatJson, &created, &createErr);
    if (FAILED(hr)) {
        if (errorDetail) {
            *errorDetail = createErr ? std::wstring(createErr) : L"HcnCreateNetwork(OpenWSA) failed";
        }
        CoFreeStr(createErr);
        return hr;
    }
    CoFreeStr(createErr);
    if (created) {
        api_.CloseNetwork(created);
    }

    *outNetworkId = newNetId;
    if (outNetworkName) {
        *outNetworkName = L"OpenWSA";
    }
    return S_OK;
}

HRESULT HcnNetworkManager::CreateVmEndpoint(
    const GUID& vmId,
    HcnEndpointInfo& outInfo,
    std::wstring* errorDetail,
    bool allowLocalNetwork) const {
    outInfo = HcnEndpointInfo{};
    if (!IsLoaded()) {
        return OLE_E_BLANK;
    }

    GUID netId{};
    std::wstring netName;
    HRESULT hr = EnsureNatNetwork(&netId, &netName, errorDetail);
    if (FAILED(hr)) {
        return hr;
    }

    HCN_NETWORK netHandle = nullptr;
    PWSTR openErr = nullptr;
    hr = api_.OpenNetwork(netId, &netHandle, &openErr);
    if (FAILED(hr) || !netHandle) {
        if (errorDetail) {
            *errorDetail = openErr ? std::wstring(openErr) : L"HcnOpenNetwork failed";
        }
        CoFreeStr(openErr);
        return FAILED(hr) ? hr : E_FAIL;
    }
    CoFreeStr(openErr);

    // Query network gateway IP (default 172.29.0.1) so firewall-isolation ACLs can allow DNS proxy
    // queries to the NAT gateway while blocking all other private/LAN traffic.
    std::wstring gatewayIp = L"172.29.0.1";
    {
        PWSTR netPropsJson = nullptr;
        PWSTR netQueryErr = nullptr;
        if (SUCCEEDED(api_.QueryNetworkProperties(netHandle, L"", &netPropsJson, &netQueryErr)) && netPropsJson) {
            const std::wstring gw = ExtractJsonStringField(netPropsJson, L"NextHop");
            if (!gw.empty()) {
                gatewayIp = gw;
            }
        }
        CoFreeStr(netPropsJson);
        CoFreeStr(netQueryErr);
    }

    GUID epId{};
    hr = CoCreateGuid(&epId);
    if (FAILED(hr)) {
        api_.CloseNetwork(netHandle);
        return hr;
    }

    const std::wstring epName = L"OpenWSA-" + HcsJsonBuilder::GuidToLowerString(vmId, false).substr(0, 8);
    const std::wstring netIdStr = HcsJsonBuilder::GuidToLowerString(netId, false);

    // Clean standard NAT endpoint (firewall isolation is enforced deterministically in Windows
    // kernel tcpip.sys via WFP OpenGuestIsolationFirewall when !allowLocalNetwork).
    const std::wstring settingsJson =
        L"{\"Name\":\"" + HcsJsonBuilder::EscapeJsonString(epName) +
        L"\",\"HostComputeNetwork\":\"" + netIdStr +
        L"\",\"SchemaVersion\":{\"Major\":2,\"Minor\":0}}";
    (void)gatewayIp;

    HCN_ENDPOINT epHandle = nullptr;
    PWSTR epErr = nullptr;
    hr = api_.CreateEndpoint(netHandle, epId, settingsJson.c_str(), &epHandle, &epErr);
    api_.CloseNetwork(netHandle);
    if (FAILED(hr) || !epHandle) {
        if (errorDetail) {
            *errorDetail = epErr ? std::wstring(epErr) : L"HcnCreateEndpoint failed";
        }
        CoFreeStr(epErr);
        return FAILED(hr) ? hr : E_FAIL;
    }
    CoFreeStr(epErr);
    const bool firewallApplied = !allowLocalNetwork;

    PWSTR propsJson = nullptr;
    PWSTR queryErr = nullptr;
    hr = api_.QueryEndpointProperties(epHandle, L"", &propsJson, &queryErr);
    api_.CloseEndpoint(epHandle);
    if (FAILED(hr) || !propsJson) {
        if (errorDetail) {
            *errorDetail = queryErr ? std::wstring(queryErr) : L"HcnQueryEndpointProperties failed";
        }
        CoFreeStr(propsJson);
        CoFreeStr(queryErr);
        DeleteVmEndpoint(epId);
        return FAILED(hr) ? hr : E_FAIL;
    }

    const std::wstring props(propsJson);
    CoFreeStr(propsJson);
    CoFreeStr(queryErr);

    outInfo.networkId = netId;
    outInfo.endpointId = epId;
    outInfo.networkName = std::move(netName);
    outInfo.guestIpAddress = ExtractJsonStringField(props, L"IpAddress");
    outInfo.hostGatewayIp = ExtractJsonStringField(props, L"NextHop");
    if (outInfo.hostGatewayIp.empty()) {
        outInfo.hostGatewayIp = ExtractJsonStringField(props, L"GatewayAddress");
    }
    outInfo.macAddress = ExtractJsonStringField(props, L"MacAddress");
    outInfo.dnsServer = ExtractJsonStringField(props, L"ServerList");
    if (outInfo.dnsServer.empty()) {
        outInfo.dnsServer = outInfo.hostGatewayIp;
    }
    const uint32_t prefix = ExtractJsonUintField(props, L"PrefixLength", 20u);
    outInfo.prefixLength = static_cast<uint8_t>(prefix <= 32u ? prefix : 20u);
    outInfo.firewallIsolated = firewallApplied;
    return S_OK;
}

HRESULT HcnNetworkManager::DeleteVmEndpoint(const GUID& endpointId) const noexcept {
    if (!IsLoaded() || !api_.DeleteEndpoint) {
        return OLE_E_BLANK;
    }
    PWSTR errRec = nullptr;
    const HRESULT hr = api_.DeleteEndpoint(endpointId, &errRec);
    CoFreeStr(errRec);
    return hr;
}

namespace {

bool ParseIpv4HostOrder(const std::wstring& ipStr, uint32_t& outHostOrder) noexcept {
    if (ipStr.empty()) return false;
    IN_ADDR addr{};
    if (InetPtonW(AF_INET, ipStr.c_str(), &addr) != 1) {
        return false;
    }
    outHostOrder = ntohl(addr.S_un.S_addr);
    return true;
}

} // namespace

HANDLE HcnNetworkManager::OpenGuestIsolationFirewall(
    const std::wstring& guestIp,
    const std::wstring& gatewayIp,
    std::wstring* errorDetail) noexcept {
    uint32_t guestAddr = 0;
    uint32_t gwAddr = 0;
    if (!ParseIpv4HostOrder(guestIp, guestAddr) || !ParseIpv4HostOrder(gatewayIp, gwAddr)) {
        if (errorDetail) *errorDetail = L"Invalid guest/gateway IPv4 for WFP isolation";
        return nullptr;
    }

    FWPM_SESSION0 session{};
    session.flags = FWPM_SESSION_FLAG_DYNAMIC;
    wchar_t sessName[] = L"OpenWSA Guest Firewall Isolation";
    session.displayData.name = sessName;

    HANDLE engine = nullptr;
    DWORD rc = FwpmEngineOpen0(nullptr, RPC_C_AUTHN_WINNT, nullptr, &session, &engine);
    if (rc != ERROR_SUCCESS || !engine) {
        if (errorDetail) *errorDetail = L"FwpmEngineOpen0 failed err=" + std::to_wstring(rc);
        return nullptr;
    }

    GUID subLayerKey{};
    if (FAILED(CoCreateGuid(&subLayerKey))) {
        FwpmEngineClose0(engine);
        return nullptr;
    }

    FWPM_SUBLAYER0 subLayer{};
    subLayer.subLayerKey = subLayerKey;
    wchar_t subName[] = L"OpenWSA Isolation Sublayer";
    subLayer.displayData.name = subName;
    subLayer.weight = 0xFF00u;

    rc = FwpmTransactionBegin0(engine, 0);
    if (rc != ERROR_SUCCESS) {
        FwpmEngineClose0(engine);
        if (errorDetail) *errorDetail = L"FwpmTransactionBegin0 failed err=" + std::to_wstring(rc);
        return nullptr;
    }

    rc = FwpmSubLayerAdd0(engine, &subLayer, nullptr);
    if (rc != ERROR_SUCCESS) {
        FwpmTransactionAbort0(engine);
        FwpmEngineClose0(engine);
        if (errorDetail) *errorDetail = L"FwpmSubLayerAdd0 failed err=" + std::to_wstring(rc);
        return nullptr;
    }

    FWP_V4_ADDR_AND_MASK guestMask{ guestAddr, 0xFFFFFFFFu };
    FWP_V4_ADDR_AND_MASK gwMask{ gwAddr, 0xFFFFFFFFu };

    auto addFilter = [&](const wchar_t* name,
                         const GUID& layerKey,
                         FWP_ACTION_TYPE action,
                         uint8_t weightVal,
                         std::vector<FWPM_FILTER_CONDITION0>& conds) -> DWORD {
        FWPM_FILTER0 f{};
        f.displayData.name = const_cast<wchar_t*>(name);
        f.layerKey = layerKey;
        f.subLayerKey = subLayerKey;
        f.weight.type = FWP_UINT8;
        f.weight.uint8 = weightVal;
        f.action.type = action;
        f.numFilterConditions = static_cast<UINT32>(conds.size());
        f.filterCondition = conds.empty() ? nullptr : conds.data();
        return FwpmFilterAdd0(engine, &f, nullptr, nullptr);
    };

    // 1. Permit Android -> Host NAT DNS proxy (gatewayIp:53 UDP & TCP) at higher weight (10)
    auto addDnsPermit = [&](uint8_t proto, const wchar_t* label) -> DWORD {
        std::vector<FWPM_FILTER_CONDITION0> c(4);
        c[0].fieldKey = FWPM_CONDITION_IP_REMOTE_ADDRESS;
        c[0].matchType = FWP_MATCH_EQUAL;
        c[0].conditionValue.type = FWP_V4_ADDR_MASK;
        c[0].conditionValue.v4AddrMask = &guestMask;

        c[1].fieldKey = FWPM_CONDITION_IP_LOCAL_ADDRESS;
        c[1].matchType = FWP_MATCH_EQUAL;
        c[1].conditionValue.type = FWP_V4_ADDR_MASK;
        c[1].conditionValue.v4AddrMask = &gwMask;

        c[2].fieldKey = FWPM_CONDITION_IP_LOCAL_PORT;
        c[2].matchType = FWP_MATCH_EQUAL;
        c[2].conditionValue.type = FWP_UINT16;
        c[2].conditionValue.uint16 = 53;

        c[3].fieldKey = FWPM_CONDITION_IP_PROTOCOL;
        c[3].matchType = FWP_MATCH_EQUAL;
        c[3].conditionValue.type = FWP_UINT8;
        c[3].conditionValue.uint8 = proto;

        return addFilter(label, FWPM_LAYER_INBOUND_TRANSPORT_V4, FWP_ACTION_PERMIT, 10, c);
    };

    rc = addDnsPermit(IPPROTO_UDP, L"OpenWSA Permit Guest DNS UDP");
    if (rc == ERROR_SUCCESS) rc = addDnsPermit(IPPROTO_TCP, L"OpenWSA Permit Guest DNS TCP");

    // 1b. Permit OpenWsaSystemUI internal host<->guest bridge (TCP port 58532 only:
    //     enables first-boot Windows->Android locale sync, theme, volume, SMTC, airplane & Windows Hello
    //     even while strict LAN/host firewall isolation is active!).
    if (rc == ERROR_SUCCESS) {
        std::vector<FWPM_FILTER_CONDITION0> c(3);
        c[0].fieldKey = FWPM_CONDITION_IP_REMOTE_ADDRESS;
        c[0].matchType = FWP_MATCH_EQUAL;
        c[0].conditionValue.type = FWP_V4_ADDR_MASK;
        c[0].conditionValue.v4AddrMask = &guestMask;

        c[1].fieldKey = FWPM_CONDITION_IP_PROTOCOL;
        c[1].matchType = FWP_MATCH_EQUAL;
        c[1].conditionValue.type = FWP_UINT8;
        c[1].conditionValue.uint8 = IPPROTO_TCP;

        c[2].fieldKey = FWPM_CONDITION_IP_REMOTE_PORT;
        c[2].matchType = FWP_MATCH_EQUAL;
        c[2].conditionValue.type = FWP_UINT16;
        c[2].conditionValue.uint16 = 58532;

        rc = addFilter(L"OpenWSA Permit Host to SysUiBridge 58532", FWPM_LAYER_ALE_AUTH_CONNECT_V4, FWP_ACTION_PERMIT, 10, c);
    }
    if (rc == ERROR_SUCCESS) {
        std::vector<FWPM_FILTER_CONDITION0> c(4);
        c[0].fieldKey = FWPM_CONDITION_IP_REMOTE_ADDRESS;
        c[0].matchType = FWP_MATCH_EQUAL;
        c[0].conditionValue.type = FWP_V4_ADDR_MASK;
        c[0].conditionValue.v4AddrMask = &guestMask;

        c[1].fieldKey = FWPM_CONDITION_IP_LOCAL_ADDRESS;
        c[1].matchType = FWP_MATCH_EQUAL;
        c[1].conditionValue.type = FWP_V4_ADDR_MASK;
        c[1].conditionValue.v4AddrMask = &gwMask;

        c[2].fieldKey = FWPM_CONDITION_IP_PROTOCOL;
        c[2].matchType = FWP_MATCH_EQUAL;
        c[2].conditionValue.type = FWP_UINT8;
        c[2].conditionValue.uint8 = IPPROTO_TCP;

        c[3].fieldKey = FWPM_CONDITION_IP_REMOTE_PORT;
        c[3].matchType = FWP_MATCH_EQUAL;
        c[3].conditionValue.type = FWP_UINT16;
        c[3].conditionValue.uint16 = 58532;

        rc = addFilter(L"OpenWSA Permit SysUiBridge 58532 Reply", FWPM_LAYER_INBOUND_TRANSPORT_V4, FWP_ACTION_PERMIT, 10, c);
    }

    // 2. Block all other Android -> Windows Host traffic (TCP, UDP, ICMP to any host IP/port) at weight 5
    if (rc == ERROR_SUCCESS) {
        std::vector<FWPM_FILTER_CONDITION0> c(1);
        c[0].fieldKey = FWPM_CONDITION_IP_REMOTE_ADDRESS;
        c[0].matchType = FWP_MATCH_EQUAL;
        c[0].conditionValue.type = FWP_V4_ADDR_MASK;
        c[0].conditionValue.v4AddrMask = &guestMask;
        rc = addFilter(L"OpenWSA Block Guest to Host", FWPM_LAYER_INBOUND_TRANSPORT_V4, FWP_ACTION_BLOCK, 5, c);
    }

    // 3. Block Windows Host -> Android unsolicited connections (ALE_AUTH_CONNECT_V4)
    if (rc == ERROR_SUCCESS) {
        std::vector<FWPM_FILTER_CONDITION0> c(1);
        c[0].fieldKey = FWPM_CONDITION_IP_REMOTE_ADDRESS;
        c[0].matchType = FWP_MATCH_EQUAL;
        c[0].conditionValue.type = FWP_V4_ADDR_MASK;
        c[0].conditionValue.v4AddrMask = &guestMask;
        rc = addFilter(L"OpenWSA Block Host to Guest", FWPM_LAYER_ALE_AUTH_CONNECT_V4, FWP_ACTION_BLOCK, 5, c);
    }

    // 4. Pre-NAT isolation on FWPM_LAYER_INBOUND_IPPACKET_V4 (runs BEFORE winnat.sys SNATs guestIp!):
    //    - Weight 10: PERMIT guestIp -> gatewayIp (so gateway DNS :53 reaches INBOUND_TRANSPORT_V4,
    //      where non-DNS gateway ports are blocked by filter #2 above).
    //    - Weight 5:  BLOCK  guestIp -> ANY private/LAN range (10/8, 172.16/12, 192.168/16, 169.254/16, 100.64/10),
    //      blocking both the Windows host's LAN IP (e.g. 10.x / 192.168.x) and all LAN peers BEFORE NAT!
    //    - Public internet destinations pass straight through to winnat.sys untouched.
    if (rc == ERROR_SUCCESS) {
        std::vector<FWPM_FILTER_CONDITION0> c(2);
        c[0].fieldKey = FWPM_CONDITION_IP_REMOTE_ADDRESS;
        c[0].matchType = FWP_MATCH_EQUAL;
        c[0].conditionValue.type = FWP_V4_ADDR_MASK;
        c[0].conditionValue.v4AddrMask = &guestMask;
        c[1].fieldKey = FWPM_CONDITION_IP_LOCAL_ADDRESS;
        c[1].matchType = FWP_MATCH_EQUAL;
        c[1].conditionValue.type = FWP_V4_ADDR_MASK;
        c[1].conditionValue.v4AddrMask = &gwMask;
        rc = addFilter(L"OpenWSA Permit Guest to Gateway PreNAT", FWPM_LAYER_INBOUND_IPPACKET_V4, FWP_ACTION_PERMIT, 10, c);
    }

    // 5. Block pre-NAT (INBOUND_IPPACKET_V4) AND forwarded (IPFORWARD_V4) traffic between Android
    //    and ALL private LAN subnets (RFC1918 + Link-Local + CGNAT).
    struct PrivateRange { uint32_t addr; uint32_t mask; };
    static constexpr PrivateRange kPrivateRanges[] = {
        { 0x0A000000u, 0xFF000000u }, // 10.0.0.0/8
        { 0xAC100000u, 0xFFF00000u }, // 172.16.0.0/12
        { 0xC0A80000u, 0xFFFF0000u }, // 192.168.0.0/16
        { 0xA9FE0000u, 0xFFFF0000u }, // 169.254.0.0/16
        { 0x64400000u, 0xFFC00000u }, // 100.64.0.0/10
    };
    for (const auto& pr : kPrivateRanges) {
        if (rc != ERROR_SUCCESS) break;
        FWP_V4_ADDR_AND_MASK lanMask{ pr.addr, pr.mask };
        // Pre-NAT Guest -> Host LAN IP / LAN peer (INBOUND_IPPACKET_V4)
        {
            std::vector<FWPM_FILTER_CONDITION0> c(2);
            c[0].fieldKey = FWPM_CONDITION_IP_REMOTE_ADDRESS;
            c[0].matchType = FWP_MATCH_EQUAL;
            c[0].conditionValue.type = FWP_V4_ADDR_MASK;
            c[0].conditionValue.v4AddrMask = &guestMask;
            c[1].fieldKey = FWPM_CONDITION_IP_LOCAL_ADDRESS;
            c[1].matchType = FWP_MATCH_EQUAL;
            c[1].conditionValue.type = FWP_V4_ADDR_MASK;
            c[1].conditionValue.v4AddrMask = &lanMask;
            rc = addFilter(L"OpenWSA Block Guest to LAN PreNAT", FWPM_LAYER_INBOUND_IPPACKET_V4, FWP_ACTION_BLOCK, 5, c);
        }
        // Routed Guest -> LAN (IPFORWARD_V4)
        if (rc == ERROR_SUCCESS) {
            std::vector<FWPM_FILTER_CONDITION0> c(2);
            c[0].fieldKey = FWPM_CONDITION_IP_SOURCE_ADDRESS;
            c[0].matchType = FWP_MATCH_EQUAL;
            c[0].conditionValue.type = FWP_V4_ADDR_MASK;
            c[0].conditionValue.v4AddrMask = &guestMask;
            c[1].fieldKey = FWPM_CONDITION_IP_DESTINATION_ADDRESS;
            c[1].matchType = FWP_MATCH_EQUAL;
            c[1].conditionValue.type = FWP_V4_ADDR_MASK;
            c[1].conditionValue.v4AddrMask = &lanMask;
            rc = addFilter(L"OpenWSA Block Guest to LAN", FWPM_LAYER_IPFORWARD_V4, FWP_ACTION_BLOCK, 5, c);
        }
        // Routed LAN -> Guest (IPFORWARD_V4)
        if (rc == ERROR_SUCCESS) {
            std::vector<FWPM_FILTER_CONDITION0> c(2);
            c[0].fieldKey = FWPM_CONDITION_IP_SOURCE_ADDRESS;
            c[0].matchType = FWP_MATCH_EQUAL;
            c[0].conditionValue.type = FWP_V4_ADDR_MASK;
            c[0].conditionValue.v4AddrMask = &lanMask;
            c[1].fieldKey = FWPM_CONDITION_IP_DESTINATION_ADDRESS;
            c[1].matchType = FWP_MATCH_EQUAL;
            c[1].conditionValue.type = FWP_V4_ADDR_MASK;
            c[1].conditionValue.v4AddrMask = &guestMask;
            rc = addFilter(L"OpenWSA Block LAN to Guest", FWPM_LAYER_IPFORWARD_V4, FWP_ACTION_BLOCK, 5, c);
        }
    }

    if (rc != ERROR_SUCCESS) {
        FwpmTransactionAbort0(engine);
        FwpmEngineClose0(engine);
        if (errorDetail) *errorDetail = L"WFP isolation filter add failed err=" + std::to_wstring(rc);
        return nullptr;
    }

    rc = FwpmTransactionCommit0(engine);
    if (rc != ERROR_SUCCESS) {
        FwpmEngineClose0(engine);
        if (errorDetail) *errorDetail = L"FwpmTransactionCommit0 failed err=" + std::to_wstring(rc);
        return nullptr;
    }

    return engine;
}

void HcnNetworkManager::CloseGuestIsolationFirewall(HANDLE& engineHandle) noexcept {
    if (engineHandle) {
        FwpmEngineClose0(engineHandle);
        engineHandle = nullptr;
    }
}

} // namespace openwsa::service
