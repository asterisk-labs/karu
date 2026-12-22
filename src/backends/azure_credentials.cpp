#include "azure_credentials.hpp"

#include "../text.hpp"
#include "credentials.hpp"
#include "crypto.hpp"
#include "url.hpp"

#include <algorithm>
#include <array>
#include <ctime>
#include <span>
#include <unordered_map>

namespace karu::backends {
namespace {

constexpr std::string_view CONNECTION_STRING = "AZURE_STORAGE_CONNECTION_STRING";

// The storage credential set as options. A SAS, a token and a key are
// alternatives, so one that is set less specifically than another is left out:
// it can belong to another account.
ProviderCredentials storage_options(const ConfigSnapshot& config, std::string_view path) {
    struct Secret {
        std::string ProviderCredentials::* member;
        std::string_view option;
        const char* connection_name;
    };
    // SAS first, the order in which a request uses them.
    static constexpr std::array<Secret, 3> SECRETS{{
        {&ProviderCredentials::sas_token, "AZURE_STORAGE_SAS_TOKEN", "sharedaccesssignature"},
        {&ProviderCredentials::bearer_token, "AZURE_STORAGE_ACCESS_TOKEN", ""},
        {&ProviderCredentials::secret_access_key, "AZURE_STORAGE_ACCESS_KEY", "accountkey"},
    }};
    const AzureConnection connection(config, path);
    const std::size_t connection_level = config.specificity(path, CONNECTION_STRING);
    ProviderCredentials result;
    std::size_t level = 0;
    const auto offer = [&](std::string& member, std::string value, std::size_t set_at) {
        if (value.empty() || set_at < level)
            return;
        if (set_at > level)
            result = {};
        level = set_at;
        if (member.empty())
            member = std::move(value);
    };
    for (const auto& [member, option, connection_name] : SECRETS) {
        offer(result.*member, config.option(path, option), config.specificity(path, option));
        offer(result.*member, connection.value(connection_name), connection_level);
    }
    result.account_name = azure_account(config, path, connection);
    return result;
}

} // namespace

AzureConnection::AzureConnection(const ConfigSnapshot& config, std::string_view path) {
    const std::string text = config.option(path, CONNECTION_STRING);
    std::size_t start = 0;
    while (start <= text.size()) {
        const std::size_t end = text.find(';', start);
        const std::string_view item = std::string_view(text).substr(start, end - start);
        const std::size_t equals = item.find('=');
        if (equals != std::string_view::npos)
            values_.emplace(lower(std::string(item.substr(0, equals))),
                            std::string(item.substr(equals + 1)));
        if (end == std::string::npos)
            break;
        start = end + 1;
    }
}

std::string AzureConnection::value(const std::string& name) const {
    const auto found = values_.find(name);
    return found == values_.end() ? std::string{} : found->second;
}

std::string azure_account(const ConfigSnapshot& config, std::string_view path,
                          const AzureConnection& connection) {
    const std::string connected = connection.value("accountname");
    constexpr std::string_view option = "AZURE_STORAGE_ACCOUNT";
    const bool closer =
        config.specificity(path, CONNECTION_STRING) > config.specificity(path, option);
    return closer && !connected.empty() ? connected : config.option(path, option, connected);
}

std::expected<ProviderCredentials, RequestError>
load_azure_credentials(const ConfigSnapshot& config, std::string_view path) {
    return load_azure_credentials(config, path,
                                  "http://169.254.169.254/metadata/identity/oauth2/token");
}

std::expected<ProviderCredentials, RequestError>
load_azure_credentials(const ConfigSnapshot& config, std::string_view path,
                       std::string_view default_imds) {
    // Prefer storage credentials, then service-principal or workload identity,
    // App Service, and finally managed identity from IMDS.
    ProviderCredentials direct = storage_options(config, path);
    if (config.has_option(path, CONNECTION_STRING))
        return direct;
    if (!direct.sas_token.empty() || !direct.bearer_token.empty() ||
        !direct.secret_access_key.empty())
        return direct;

    const std::string tenant = config.option(path, "AZURE_TENANT_ID");
    const std::string client = config.option(path, "AZURE_CLIENT_ID");
    // Azure's SDKs also try the secret first; a cluster can set the token file in
    // every container.
    constexpr std::string_view secret_option = "AZURE_CLIENT_SECRET";
    const std::string_view proof_option =
        config.preferred(path, secret_option, "AZURE_FEDERATED_TOKEN_FILE");
    const std::string proof = config.option(path, proof_option);
    if (!tenant.empty() && !client.empty() && !proof.empty()) {
        std::string grant;
        if (proof_option == secret_option) {
            grant = "&client_secret=" + form_encode(proof);
        } else {
            auto assertion =
                read_text_file(config.expand_user_path(proof), "Azure federated token");
            if (!assertion)
                return std::unexpected(assertion.error());
            grant = "&client_assertion_type=urn%3Aietf%3Aparams%3Aoauth%3Aclient-assertion-type%"
                    "3Ajwt-bearer&client_assertion=" +
                    form_encode(trim(std::move(*assertion)));
        }
        const std::string authority = without_trailing_slash(
            config.option(path, "AZURE_AUTHORITY_HOST", "https://login.microsoftonline.com"));
        const std::string scope =
            config.option(path, "AZURE_STORAGE_SCOPE", "https://storage.azure.com/.default");
        return oauth_token("Azure service principal token request",
                           authority + "/" + form_encode(tenant) + "/oauth2/v2.0/token",
                           "client_id=" + form_encode(client) + grant +
                               "&scope=" + form_encode(scope) + "&grant_type=client_credentials",
                           {}, config.http_options(path));
    }

    const std::string storage_resource =
        config.option(path, "AZURE_STORAGE_RESOURCE", "https://storage.azure.com/");
    const std::string imds_object = config.option(path, "AZURE_IMDS_OBJECT_ID");
    const std::string imds_client = config.option(path, "AZURE_IMDS_CLIENT_ID", client);
    const std::string imds_resource = config.option(path, "AZURE_IMDS_MSI_RES_ID");
    const int selector_count = static_cast<int>(!imds_object.empty()) +
                               static_cast<int>(!imds_client.empty()) +
                               static_cast<int>(!imds_resource.empty());
    if (selector_count > 1) {
        return std::unexpected(RequestError{
            KARU_ERR_CONFIG,
            "set only one Azure managed-identity selector: object ID, client ID, or resource ID"});
    }
    // App Service and the instance metadata service name the resource ID differently.
    const auto add_identity_selector = [&](std::string& url, std::string_view resource_name) {
        if (!imds_object.empty())
            url += "&object_id=" + form_encode(imds_object);
        else if (!imds_client.empty())
            url += "&client_id=" + form_encode(imds_client);
        else if (!imds_resource.empty())
            url += concat("&", resource_name, "=", form_encode(imds_resource));
    };
    const std::string identity_endpoint = config.option(path, "IDENTITY_ENDPOINT");
    if (!identity_endpoint.empty()) {
        std::string url = identity_endpoint;
        url += (url.find('?') == std::string::npos ? "?" : "&");
        url += "api-version=2019-08-01&resource=" + form_encode(storage_resource);
        add_identity_selector(url, "mi_res_id");
        std::vector<Header> headers;
        const std::string identity_header = config.option(path, "IDENTITY_HEADER");
        if (!identity_header.empty())
            headers.emplace_back("X-IDENTITY-HEADER", identity_header);
        auto response = credential_request("GET", url, {}, headers, 2, config.http_options(path));
        if (!response)
            return std::unexpected(response.error());
        if (response->status < 200 || response->status >= 300) {
            return std::unexpected(
                RequestError{KARU_ERR_CREDENTIALS, concat("Azure App Service identity returned ",
                                                          failed_response(*response))});
        }
        ProviderCredentials result;
        result.bearer_token = json_string(response->body, "access_token").value_or("");
        result.expires_at = json_integer(response->body, "expires_on")
                                .value_or(static_cast<std::int64_t>(std::time(nullptr)) + 3600);
        if (result.bearer_token.empty()) {
            return std::unexpected(RequestError{
                KARU_ERR_CREDENTIALS, "Azure App Service identity response has no access token"});
        }
        return result;
    }

    if (!config.discover_default_credentials() && !config.has_option(path, "IMDS_ENDPOINT"))
        return direct;
    std::string imds = config.option(path, "IMDS_ENDPOINT", default_imds);
    imds += (imds.find('?') == std::string::npos ? "?" : "&");
    imds += "api-version=2018-02-01&resource=" + form_encode(storage_resource);
    add_identity_selector(imds, "msi_res_id");
    auto response =
        credential_request("GET", imds, {}, {{"Metadata", "true"}}, 1, config.http_options(path));
    if (!response && config.has_option(path, "IMDS_ENDPOINT"))
        return std::unexpected(response.error());
    if (response && (response->status < 200 || response->status >= 300) &&
        config.has_option(path, "IMDS_ENDPOINT")) {
        return std::unexpected(
            RequestError{KARU_ERR_CREDENTIALS, concat("Azure managed identity endpoint returned ",
                                                      failed_response(*response))});
    }
    if (response && response->status >= 200 && response->status < 300) {
        ProviderCredentials result;
        result.bearer_token = json_string(response->body, "access_token").value_or("");
        result.expires_at = json_integer(response->body, "expires_on")
                                .value_or(static_cast<std::int64_t>(std::time(nullptr)) + 3600);
        if (!result.bearer_token.empty())
            return result;
        if (config.has_option(path, "IMDS_ENDPOINT")) {
            return std::unexpected(
                RequestError{KARU_ERR_CREDENTIALS,
                             "Azure managed identity endpoint response has no access token"});
        }
    }
    return direct;
}

} // namespace karu::backends
