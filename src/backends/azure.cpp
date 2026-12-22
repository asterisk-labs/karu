#include "../text.hpp"
#include "azure_credentials.hpp"
#include "contract.hpp"
#include "crypto.hpp"
#include "url.hpp"

#include <algorithm>
#include <array>
#include <ctime>
#include <span>

namespace karu::backends {
namespace {

// Sent on every request. Without it Azure serves anonymous requests as 2009-09-19,
// whose unquoted ETags cannot pin reads, and SAS requests as the token's sv. The sv
// still decides how Azure checks the SAS itself.
constexpr std::string_view SERVICE_VERSION = "2023-11-03";

constexpr std::array<std::string_view, 18> CREDENTIAL_OPTIONS{"AZURE_STORAGE_CONNECTION_STRING",
                                                              "AZURE_STORAGE_ACCOUNT",
                                                              "AZURE_STORAGE_ACCESS_KEY",
                                                              "AZURE_STORAGE_SAS_TOKEN",
                                                              "AZURE_STORAGE_ACCESS_TOKEN",
                                                              "AZURE_TENANT_ID",
                                                              "AZURE_CLIENT_ID",
                                                              "AZURE_CLIENT_SECRET",
                                                              "AZURE_FEDERATED_TOKEN_FILE",
                                                              "AZURE_AUTHORITY_HOST",
                                                              "AZURE_STORAGE_SCOPE",
                                                              "AZURE_STORAGE_RESOURCE",
                                                              "AZURE_IMDS_OBJECT_ID",
                                                              "AZURE_IMDS_CLIENT_ID",
                                                              "AZURE_IMDS_MSI_RES_ID",
                                                              "IDENTITY_ENDPOINT",
                                                              "IDENTITY_HEADER",
                                                              "IMDS_ENDPOINT"};

std::expected<std::vector<unsigned char>, RequestError> decode_base64(std::string value,
                                                                      std::string_view context) {
    value.erase(std::remove_if(value.begin(), value.end(), ascii_space), value.end());
    if (value.empty() || value.size() % 4 != 0)
        return std::unexpected(
            RequestError{KARU_ERR_CREDENTIALS, std::string(context) + " is not base64"});
    std::vector<unsigned char> result(value.size() / 4 * 3);
    const int decoded =
        EVP_DecodeBlock(result.data(), reinterpret_cast<const unsigned char*>(value.data()),
                        static_cast<int>(value.size()));
    if (decoded < 0)
        return std::unexpected(
            RequestError{KARU_ERR_CREDENTIALS, std::string(context) + " is not base64"});
    std::size_t length = static_cast<std::size_t>(decoded);
    if (value.ends_with("=="))
        length -= 2;
    else if (value.ends_with('='))
        --length;
    result.resize(length);
    return result;
}

std::expected<PreparedRequest, RequestError>
prepare_azure(const ConfigSnapshot& config, const Resolved& object,
              const ProviderCredentials* credentials, std::string_view range,
              std::string_view if_match, std::time_t signing_time) {
    const std::string& path = object.canonical_uri;
    const AzureConnection connection(config, path);
    const std::string account_name = credentials != nullptr && !credentials->account_name.empty()
                                         ? credentials->account_name
                                         : azure_account(config, path, connection);

    std::string endpoint = config.option(path, "AZURE_STORAGE_ENDPOINT");
    if (endpoint.empty())
        endpoint = connection.value(object.azure_dfs ? "dfsendpoint" : "blobendpoint");
    if (endpoint.empty()) {
        if (account_name.empty()) {
            return std::unexpected(
                RequestError{KARU_ERR_CONFIG,
                             path + ": Azure needs AZURE_STORAGE_ACCOUNT or an explicit endpoint"});
        }
        std::string suffix = connection.value("endpointsuffix");
        if (suffix.empty())
            suffix = "core.windows.net";
        // Both become the request host, whichever source supplied them.
        // DNS is case-insensitive, so a mixed-case account still names the right host.
        if (account_name.size() < 3 || account_name.size() > 24 ||
            !std::ranges::all_of(account_name, [](char c) { return ascii_alnum(c); })) {
            return std::unexpected(
                RequestError{KARU_ERR_CONFIG, path + ": Azure account names have 3 to 24 letters "
                                                     "and digits"});
        }
        if (!std::ranges::all_of(suffix,
                                 [](char c) { return ascii_alnum(c) || c == '.' || c == '-'; })) {
            return std::unexpected(
                RequestError{KARU_ERR_CONFIG, "Azure EndpointSuffix is not a host name"});
        }
        std::string protocol = lower(connection.value("defaultendpointsprotocol"));
        if (protocol.empty())
            protocol = "https";
        if (protocol != "http" && protocol != "https") {
            return std::unexpected(RequestError{
                KARU_ERR_CONFIG, "Azure DefaultEndpointsProtocol must be http or https"});
        }
        endpoint =
            protocol + "://" + account_name + (object.azure_dfs ? ".dfs." : ".blob.") + suffix;
    } else {
        auto normalized_endpoint = http_endpoint(std::move(endpoint), "AZURE_STORAGE_ENDPOINT");
        if (!normalized_endpoint)
            return std::unexpected(normalized_endpoint.error());
        endpoint = std::move(*normalized_endpoint);
    }
    auto endpoint_parts = split_url(endpoint);
    if (!endpoint_parts)
        return std::unexpected(endpoint_parts.error());
    if (!endpoint_parts->query.empty())
        return std::unexpected(
            RequestError{KARU_ERR_CONFIG, "AZURE_STORAGE_ENDPOINT cannot contain a query"});
    std::string url = append_object(endpoint, object.container, object.key);

    std::vector<Header> headers;
    if (!if_match.empty())
        headers.emplace_back("If-Match", if_match);
    headers.emplace_back("x-ms-version", SERVICE_VERSION);
    if (credentials == nullptr)
        return PreparedRequest{std::move(url), std::move(headers)};
    if (!credentials->sas_token.empty()) {
        std::string sas = credentials->sas_token;
        while (!sas.empty() && (sas.front() == '?' || sas.front() == '&'))
            sas.erase(sas.begin());
        url += (url.find('?') == std::string::npos ? "?" : "&") + sas;
        PreparedRequest request{std::move(url), std::move(headers)};
        request.http.follow_redirects = false;
        return request;
    }
    if (!credentials->bearer_token.empty()) {
        headers.emplace_back("Authorization", "Bearer " + credentials->bearer_token);
        PreparedRequest request{std::move(url), std::move(headers)};
        request.http.follow_redirects = false;
        return request;
    }
    if (account_name.empty() || credentials->secret_access_key.empty()) {
        return std::unexpected(RequestError{
            KARU_ERR_CREDENTIALS, path + ": no Azure credentials; configure a SAS, access token or "
                                         "account key, install a custom provider, or set "
                                         "AZURE_NO_SIGN_REQUEST=YES"});
    }

    auto decoded_key = decode_base64(credentials->secret_access_key, "AZURE_STORAGE_ACCESS_KEY");
    if (!decoded_key)
        return std::unexpected(decoded_key.error());
    const std::string date = rfc7231_date(signing_time);
    const std::string canonical_headers =
        "x-ms-date:" + date + "\nx-ms-version:" + std::string(SERVICE_VERSION) + "\n";
    auto url_parts = split_url(url);
    if (!url_parts)
        return std::unexpected(url_parts.error());
    const std::string canonical_resource = "/" + account_name + url_parts->path;
    const std::array<std::string_view, 11> standard_headers{"", "",       "", "", "",   "",
                                                            "", if_match, "", "", range};
    std::string string_to_sign = "GET\n";
    for (std::string_view value : standard_headers) {
        string_to_sign.append(value);
        string_to_sign.push_back('\n');
    }
    string_to_sign += canonical_headers + canonical_resource;
    auto signature = hmac_sha256(*decoded_key, string_to_sign);
    if (!signature)
        return std::unexpected(signature.error());
    headers.emplace_back("x-ms-date", date);
    headers.emplace_back("Authorization", "SharedKey " + account_name + ":" + base64(*signature));
    PreparedRequest request{std::move(url), std::move(headers)};
    request.http.follow_redirects = false;
    return request;
}

} // namespace

const CloudProvider& azure_provider() noexcept {
    static const CloudProvider provider{
        Backend::Azure,
        KARU_CREDENTIALS_AZURE,
        "AZURE_NO_SIGN_REQUEST",
        false,
        CREDENTIAL_OPTIONS,
        load_azure_credentials,
        [](const RequestContext& request) {
            return prepare_azure(request.config, request.object, request.credentials, request.range,
                                 request.if_match, request.signing_time);
        }};
    return provider;
}

} // namespace karu::backends
