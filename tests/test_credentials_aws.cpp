#include "backends/aws_profile.hpp"
#include "backends/credentials.hpp"
#include "backends/s3_credentials.hpp"
#include "config_options.hpp"
#include "credential_support.hpp"
#include "test_support.hpp"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <expected>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#ifndef _WIN32
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace karu::test {
namespace {

using Loaded = std::expected<ProviderCredentials, RequestError>;

// The AWS loader keeps no reference to the snapshot, so a temporary is safe.
Loaded load(const ConfigBuilder& builder, std::string_view path = "/vsis3/bucket/key") {
    return backends::load_aws_credentials(must_freeze(builder), path);
}

void denied(int line, const Loaded& result, std::string_view message) {
    if (result) {
        fail(line, "expected a credential failure, got access key '" + result->access_key_id + "'");
        return;
    }
    if (result.error().status != KARU_ERR_CREDENTIALS) {
        fail(line, "expected KARU_ERR_CREDENTIALS, got status " +
                       std::to_string(static_cast<int>(result.error().status)));
    }
    string_at(line, result.error().message, message, "error message");
}

// For failures whose tail is libcurl's platform-specific text.
void denied_prefix(int line, const Loaded& result, std::string_view prefix) {
    if (result) {
        fail(line, "expected a credential failure, got access key '" + result->access_key_id + "'");
        return;
    }
    if (result.error().status != KARU_ERR_CREDENTIALS) {
        fail(line, "expected KARU_ERR_CREDENTIALS, got status " +
                       std::to_string(static_cast<int>(result.error().status)));
    }
    if (!result.error().message.starts_with(prefix)) {
        fail(line, "expected a message starting with '" + std::string(prefix) + "', got '" +
                       result.error().message + "'");
    }
}

void expect_credentials(int line, const Loaded& result, std::string_view key,
                        std::string_view secret, std::string_view token, std::string_view region) {
    if (!result) {
        fail(line, "expected credentials, got '" + result.error().message + "'");
        return;
    }
    string_at(line, result->access_key_id, key, "access_key_id");
    string_at(line, result->secret_access_key, secret, "secret_access_key");
    string_at(line, result->session_token, token, "session_token");
    string_at(line, result->region, region, "region");
}

void contains(int line, const std::string& haystack, std::string_view needle) {
    if (haystack.find(needle) == std::string::npos)
        fail(line, "the fixture never saw '" + std::string(needle) + "'");
}

void lacks(int line, const std::string& haystack, std::string_view needle) {
    if (haystack.find(needle) != std::string::npos)
        fail(line, "the fixture unexpectedly saw '" + std::string(needle) + "'");
}

void direct_keys() {
    SECTION("AWS explicit access keys");
    ConfigBuilder complete = empty_builder();
    OK(complete.set("AWS_ACCESS_KEY_ID", "AKIDIRECT"));
    OK(complete.set("AWS_SECRET_ACCESS_KEY", "secret-direct"));
    OK(complete.set("AWS_SESSION_TOKEN", "token-direct"));
    // The container endpoint and the missing profile would both fail further down.
    OK(complete.set("AWS_CONTAINER_CREDENTIALS_FULL_URI", "http://creds.example.com/creds"));
    OK(complete.set("AWS_PROFILE", "nope"));
    auto direct = load(complete);
    expect_credentials(__LINE__, direct, "AKIDIRECT", "secret-direct", "token-direct", "");
    if (direct)
        EQ(direct->expires_at, 0);

    // A path rule overrides the global keys only for paths under its prefix,
    // and the s3:// spelling has to canonicalise to /vsis3/ to match.
    ConfigBuilder scoped = empty_builder();
    OK(scoped.set("AWS_ACCESS_KEY_ID", "AKIGLOBAL"));
    OK(scoped.set("AWS_SECRET_ACCESS_KEY", "secret-global"));
    OK(scoped.set_path("/vsis3/bucket", "AWS_ACCESS_KEY_ID", "AKIPATH"));
    OK(scoped.set_path("/vsis3/bucket", "AWS_SECRET_ACCESS_KEY", "secret-path"));
    const ConfigSnapshot scoped_config = must_freeze(scoped);
    expect_credentials(__LINE__, backends::load_aws_credentials(scoped_config, "s3://bucket/key"),
                       "AKIPATH", "secret-path", "", "");
    expect_credentials(__LINE__, backends::load_aws_credentials(scoped_config, "/vsis3/other/key"),
                       "AKIGLOBAL", "secret-global", "", "");

    // The path is quoted back verbatim, so the raw s3:// spelling must survive.
    ConfigBuilder key_only = empty_builder();
    OK(key_only.set("AWS_ACCESS_KEY_ID", "AKIDONLY"));
    denied(__LINE__, load(key_only, "/vsis3/bucket/key"),
           "AWS access key and secret must be set together");

    ConfigBuilder secret_only = empty_builder();
    OK(secret_only.set("AWS_SECRET_ACCESS_KEY", "secret-only"));
    denied(__LINE__, load(secret_only, "s3://bucket/key"),
           "AWS access key and secret must be set together");
}

void profile_files() {
    SECTION("AWS profile files");
    const TempTree tree("aws_profile_files");
    const std::string config_path = tree.write("config", "[profile other]\nregion = us-east-2\n");
    const std::string credentials_path =
        tree.write("credentials", "[other]\naws_access_key_id = AKIOTHER\n"
                                  "aws_secret_access_key = other\n");

    // Both files parse; the named profile simply is not in either of them.
    ConfigBuilder named = empty_builder();
    OK(named.set("AWS_CONFIG_FILE", config_path.c_str()));
    OK(named.set("AWS_SHARED_CREDENTIALS_FILE", credentials_path.c_str()));
    OK(named.set("AWS_PROFILE", "work"));
    denied(__LINE__, load(named), "AWS profile 'work' was not found");

    // AWS_DEFAULT_PROFILE folds onto AWS_PROFILE, so has_option must see it too
    // or the explicit-profile guard would silently stop firing for that spelling.
    ConfigBuilder alias = empty_builder();
    OK(alias.set("AWS_CONFIG_FILE", config_path.c_str()));
    OK(alias.set("AWS_SHARED_CREDENTIALS_FILE", credentials_path.c_str()));
    OK(alias.set("AWS_DEFAULT_PROFILE", "work"));
    denied(__LINE__, load(alias), "AWS profile 'work' was not found");

    const std::string absent_config = tree.absent("absent-config");
    ConfigBuilder no_config = empty_builder();
    OK(no_config.set("AWS_CONFIG_FILE", absent_config.c_str()));
    denied(__LINE__, load(no_config), "AWS config file does not exist: '" + absent_config + "'");

    const std::string default_config =
        tree.write("default-config", "[default]\nregion = us-east-1\n");
    const std::string absent_credentials = tree.absent("absent-credentials");
    ConfigBuilder no_credentials = empty_builder();
    OK(no_credentials.set("AWS_CONFIG_FILE", default_config.c_str()));
    OK(no_credentials.set("AWS_SHARED_CREDENTIALS_FILE", absent_credentials.c_str()));
    denied(__LINE__, load(no_credentials),
           "AWS shared credentials file does not exist: '" + absent_credentials + "'");

    // An over-length name makes std::filesystem::exists fail. Windows may report
    // "not found" instead, so the message is only checked when the stat failed.
    const std::string oversized(5000, 'x');
    ConfigBuilder unstattable = empty_builder();
    OK(unstattable.set("AWS_SHARED_CREDENTIALS_FILE", oversized.c_str()));
    auto inspected = load(unstattable);
    OK(!inspected);
    if (!inspected) {
        EQ(inspected.error().status, KARU_ERR_CREDENTIALS);
        if (inspected.error().message.find("cannot inspect") != std::string::npos) {
            OK(inspected.error().message.starts_with(
                "AWS shared credentials file: cannot inspect '"));
        }
    }

    constexpr std::size_t one_mib = 1u << 20;
    const std::string too_large = tree.write("big-config", std::string(one_mib + 1, 'x'));
    ConfigBuilder oversize = empty_builder();
    OK(oversize.set("AWS_CONFIG_FILE", too_large.c_str()));
    denied(__LINE__, load(oversize), "AWS config: file exceeds 1 MiB");

    // Exactly 1 MiB is still readable; it parses to nothing, so the result is anonymous.
    const std::string at_limit_path = tree.write("exact-config", std::string(one_mib, 'x'));
    ConfigBuilder at_limit = empty_builder();
    OK(at_limit.set("AWS_CONFIG_FILE", at_limit_path.c_str()));
    expect_credentials(__LINE__, load(at_limit), "", "", "", "");
}

void profile_values() {
    SECTION("AWS profile values");
    const TempTree tree("aws_profile_values");
    // The orphan, the comments and the separator-less line are dropped; the upper-case
    // key in the credentials file is folded before it overrides the config file.
    const std::string config_path =
        tree.write("config", "orphan = 1\n; comment\n# another\n[profile work]\n"
                             "region = us-east-2\naws_access_key_id = FROM_CONFIG\n"
                             "aws_secret_access_key = from-config\n"
                             "aws_session_token = from-config\n"
                             "credential_process = exit 9\n"
                             "stray line with no separator\n");
    const std::string credentials_path =
        tree.write("credentials", "[work]\nAWS_ACCESS_KEY_ID = FROM_CREDENTIALS\n"
                                  "aws_secret_access_key = from-credentials\n");
    ConfigBuilder merged = empty_builder();
    OK(merged.set("AWS_CONFIG_FILE", config_path.c_str()));
    OK(merged.set("AWS_SHARED_CREDENTIALS_FILE", credentials_path.c_str()));
    OK(merged.set("AWS_PROFILE", "work"));
    auto profile = load(merged);
    // The keys of the credentials file also win over the credential_process.
    expect_credentials(__LINE__, profile, "FROM_CREDENTIALS", "from-credentials", "", "us-east-2");
    if (profile)
        EQ(profile->expires_at, 0);

    const std::string key_only_path =
        tree.write("key-only", "[default]\naws_access_key_id = AKIPROFILE\n");
    ConfigBuilder key_only = empty_builder();
    OK(key_only.set("AWS_SHARED_CREDENTIALS_FILE", key_only_path.c_str()));
    denied(__LINE__, load(key_only), "AWS profile access key and secret must be set together");

    const std::string secret_only_path =
        tree.write("secret-only", "[default]\naws_secret_access_key = profile-secret\n");
    ConfigBuilder secret_only = empty_builder();
    OK(secret_only.set("AWS_SHARED_CREDENTIALS_FILE", secret_only_path.c_str()));
    denied(__LINE__, load(secret_only), "AWS profile access key and secret must be set together");

    // Half a key in one file is not completed with the other half of another key.
    const std::string whole_path =
        tree.write("whole", "[default]\naws_access_key_id = FROM_CONFIG\n"
                            "aws_secret_access_key = from-config\n");
    ConfigBuilder split = empty_builder();
    OK(split.set("AWS_CONFIG_FILE", whole_path.c_str()));
    OK(split.set("AWS_SHARED_CREDENTIALS_FILE", secret_only_path.c_str()));
    denied(__LINE__, load(split), "AWS profile access key and secret must be set together");
    const std::string token_only_path =
        tree.write("token-only", "[default]\naws_session_token = stray\n");
    OK(split.set("AWS_SHARED_CREDENTIALS_FILE", token_only_path.c_str()));
    expect_credentials(__LINE__, load(split), "FROM_CONFIG", "from-config", "", "");

    const std::string sso_session_path =
        tree.write("sso-session", "[default]\nsso_session = corp\nsso_account_id = 1234\n");
    ConfigBuilder sso_session = empty_builder();
    OK(sso_session.set("AWS_CONFIG_FILE", sso_session_path.c_str()));
    denied(__LINE__, load(sso_session),
           "AWS IAM Identity Center profiles require a custom credential provider");

    // read_ini splits on the first of "=:", so the '=' here wins and the URL
    // keeps its scheme; a key written with ':' instead would truncate it.
    const std::string sso_url_path =
        tree.write("sso-url", "[default]\nsso_start_url = https://example.awsapps.com/start\n");
    ConfigBuilder sso_url = empty_builder();
    OK(sso_url.set("AWS_CONFIG_FILE", sso_url_path.c_str()));
    denied(__LINE__, load(sso_url),
           "AWS IAM Identity Center profiles require a custom credential provider");

    const std::string source_path =
        tree.write("source", "[default]\nsource_profile = base\nregion = eu-west-1\n");
    ConfigBuilder source_profile = empty_builder();
    OK(source_profile.set("AWS_CONFIG_FILE", source_path.c_str()));
    denied(__LINE__, load(source_profile),
           "AWS AssumeRole profiles require a custom credential provider");

    // A web identity token file with no role never reaches the STS exchange,
    // so it falls into the same AssumeRole rejection.
    const std::string token_path = tree.write("token", "fixture-token\n");
    const std::string orphan_token_config =
        tree.write("orphan-token", "[default]\nweb_identity_token_file = " + token_path + "\n");
    ConfigBuilder orphan_token = empty_builder();
    OK(orphan_token.set("AWS_CONFIG_FILE", orphan_token_config.c_str()));
    denied(__LINE__, load(orphan_token),
           "AWS AssumeRole profiles require a custom credential provider");

    constexpr std::string_view chained =
        "AWS chained AssumeRole profiles require a custom credential provider; "
        "credential_process and web identity profiles are supported natively";
    // On its own the variable does not say how to assume the role, so the chain goes on.
    ConfigBuilder role_from_option = empty_builder();
    OK(role_from_option.set("AWS_ROLE_ARN", "arn:aws:iam::123456789012:role/karu"));
    expect_credentials(__LINE__, load(role_from_option), "", "", "", "");

    const std::string role_config =
        tree.write("role", "[default]\nrole_arn = arn:aws:iam::123456789012:role/karu\n");
    ConfigBuilder role_from_profile = empty_builder();
    OK(role_from_profile.set("AWS_CONFIG_FILE", role_config.c_str()));
    denied(__LINE__, load(role_from_profile), chained);
}

void credential_process_cases() {
    SECTION("AWS credential_process");
    const TempTree tree("aws_credential_process");
    // The helper modes run this very binary, which is the only command spelling
    // that behaves identically under cmd.exe and sh.
    const std::string ok_config =
        tree.write("ok-config", "[default]\nregion = ap-south-1\ncredential_process = " +
                                    credential_process_command("ok") + "\n");
    ConfigBuilder helper = empty_builder();
    OK(helper.set("AWS_CONFIG_FILE", ok_config.c_str()));
    auto helped = load(helper);
    // The helper spells the token "SessionToken", not "Token".
    expect_credentials(__LINE__, helped, "AKIAHELPER", "helper-secret", "helper-token",
                       "ap-south-1");
    if (helped)
        OK(helped->expires_at > static_cast<std::int64_t>(std::time(nullptr)));

#ifndef _WIN32
    // With stdout closed the pipe takes descriptor 1, which the helper still needs.
    std::fflush(stdout);
    const int saved_stdout = ::dup(STDOUT_FILENO);
    ::close(STDOUT_FILENO);
    auto without_stdout = load(helper);
    ::dup2(saved_stdout, STDOUT_FILENO);
    ::close(saved_stdout);
    expect_credentials(__LINE__, without_stdout, "AKIAHELPER", "helper-secret", "helper-token",
                       "ap-south-1");
#endif

    const std::string incomplete_config = tree.write(
        "incomplete-config",
        "[default]\ncredential_process = " + credential_process_command("incomplete") + "\n");
    ConfigBuilder incomplete = empty_builder();
    OK(incomplete.set("AWS_CONFIG_FILE", incomplete_config.c_str()));
    denied(__LINE__, load(incomplete), "AWS credential_process response is incomplete");

    const std::string failing_config =
        tree.write("failing-config",
                   "[default]\ncredential_process = " + credential_process_command("fail") + "\n");
    ConfigBuilder failing = empty_builder();
    OK(failing.set("AWS_CONFIG_FILE", failing_config.c_str()));
    denied(__LINE__, load(failing), "AWS credential_process exited with status 3");

    const std::string flood_config =
        tree.write("flood-config",
                   "[default]\ncredential_process = " + credential_process_command("flood") + "\n");
    ConfigBuilder flood = empty_builder();
    OK(flood.set("AWS_CONFIG_FILE", flood_config.c_str()));
    const auto flood_started = std::chrono::steady_clock::now();
    denied(__LINE__, load(flood), "AWS credential_process returned more than 1 MiB");
    // The command runs under the 120 s default request timeout, so a regression
    // that stops enforcing the cap would otherwise stall the whole suite.
    OK(std::chrono::steady_clock::now() - flood_started < std::chrono::seconds(10));

    // An embedded NUL is the one portable way to make run_command refuse before
    // it spawns anything; read_text_file is binary, so the byte survives the ini.
    std::string nul_contents = "[default]\ncredential_process = echo";
    nul_contents.push_back('\0');
    nul_contents += "hi\n";
    const std::string nul_config = tree.write("nul-config", nul_contents);
    ConfigBuilder cannot_start = empty_builder();
    OK(cannot_start.set("AWS_CONFIG_FILE", nul_config.c_str()));
    denied_prefix(__LINE__, load(cannot_start), "AWS credential_process could not start: ");
}

void json_documents() {
    SECTION("AWS credential JSON decoding");
    const auto shadowed_key = backends::aws_json_credentials(
        R"({"note":"AccessKeyId","AccessKeyId":"AKIAREAL","SecretAccessKey":"s"})");
    EQS(shadowed_key.access_key_id, "AKIAREAL");
    EQS(shadowed_key.secret_access_key, "s");
    EQ(shadowed_key.expires_at, 0);

    const auto numeric =
        backends::aws_json_credentials(R"({"AccessKeyId":123,"SecretAccessKey":"s"})");
    EQS(numeric.access_key_id, "");

    const auto escaped = backends::aws_json_credentials(
        "{\"AccessKeyId\":\"A\\/B\",\"SecretAccessKey\":\"x\\ty\\nz\\\\w\\\"q\\b\\f\\r\"}");
    EQS(escaped.access_key_id, "A/B");
    EQS(escaped.secret_access_key, "x\ty\nz\\w\"q\b\f\r");

    const auto bad_escape =
        backends::aws_json_credentials(R"({"AccessKeyId":"a\qb","SecretAccessKey":"s"})");
    EQS(bad_escape.access_key_id, "");

    const auto unterminated = backends::aws_json_credentials(R"({"AccessKeyId":"unterminated)");
    EQS(unterminated.access_key_id, "");

    // "Token" must not match inside "SessionToken".
    const auto session_spelling = backends::aws_json_credentials(
        R"({"AccessKeyId":"A","SecretAccessKey":"s","SessionToken":"t"})");
    EQS(session_spelling.session_token, "t");
    const auto token_spelling = backends::aws_json_credentials(
        R"({"AccessKeyId":"A","SecretAccessKey":"s","Token":"t","SessionToken":"ignored"})");
    EQS(token_spelling.session_token, "t");

    // An unparsable Expiration becomes zero rather than an error, which is why
    // the loaders can treat "expired" and "malformed" as one rejection.
    const auto bad_expiry = backends::aws_json_credentials(
        R"({"AccessKeyId":"A","SecretAccessKey":"s","Token":"t","Expiration":"not-a-date"})");
    EQ(bad_expiry.expires_at, 0);
    const auto past_expiry =
        backends::aws_json_credentials(R"({"AccessKeyId":"A","SecretAccessKey":"s","Token":"t",)"
                                       R"("Expiration":"2001-02-03T04:05:06Z"})");
    EQ(past_expiry.expires_at, 981'173'106);
}

void web_identity_failures() {
    SECTION("AWS web identity failures");
    const TempTree tree("aws_web_identity_failures");
    const std::string absent_token = tree.absent("absent-token");
    ConfigBuilder missing_token = empty_builder();
    OK(missing_token.set("AWS_ROLE_ARN", "arn:aws:iam::123456789012:role/karu"));
    OK(missing_token.set("AWS_WEB_IDENTITY_TOKEN_FILE", absent_token.c_str()));
    // Nothing listens on port 9; the token read comes first, so it is never dialled.
    OK(missing_token.set("AWS_STS_ENDPOINT", "http://127.0.0.1:9/unused"));
    denied(__LINE__, load(missing_token),
           "AWS web identity token: cannot open '" + absent_token + "'");

    const std::string huge_token = tree.write("huge-token", std::string((1u << 20) + 1, 'A'));
    ConfigBuilder oversize_token = empty_builder();
    OK(oversize_token.set("AWS_ROLE_ARN", "arn:aws:iam::123456789012:role/karu"));
    OK(oversize_token.set("AWS_WEB_IDENTITY_TOKEN_FILE", huge_token.c_str()));
    OK(oversize_token.set("AWS_STS_ENDPOINT", "http://127.0.0.1:9/unused"));
    denied(__LINE__, load(oversize_token), "AWS web identity token: file exceeds 1 MiB");

    const std::string token_path = tree.write("token", "fixture-token\n");
    const auto with_endpoint = [&](const std::string& endpoint) {
        ConfigBuilder builder = empty_builder();
        OK(builder.set("AWS_ROLE_ARN", "arn:aws:iam::123456789012:role/karu"));
        OK(builder.set("AWS_WEB_IDENTITY_TOKEN_FILE", token_path.c_str()));
        OK(builder.set("AWS_STS_ENDPOINT", endpoint.c_str()));
        return load(builder);
    };

    // A refused connection must surface as a transport error, never as an
    // "HTTP 0" response that the status check would then misreport.
    auto refused = with_endpoint("http://127.0.0.1:9/sts");
    denied_prefix(__LINE__, refused, "credential endpoint: ");
    if (!refused)
        lacks(__LINE__, refused.error().message, "AWS web identity exchange returned HTTP 0");

    denied(__LINE__, with_endpoint(fixture_url("/aws/sts/denied")),
           "AWS web identity exchange returned HTTP 403: AccessDenied");
    // The fixture omits SecretAccessKey.
    denied(__LINE__, with_endpoint(fixture_url("/aws/sts/incomplete")),
           "AWS web identity response is incomplete");

    // A missing close tag. /_count echoes its `path` query value, which puts this
    // body on the wire without a new route.
    const std::string unterminated = fixture_url(
        "/_count?path=<AccessKeyId>ASIASTSFIXTURE</AccessKeyId><SessionToken>unterminated");
    denied(__LINE__, with_endpoint(unterminated), "AWS web identity response is incomplete");
    // Every string is present here; only the expiry check can reject it.
    denied(__LINE__, with_endpoint(fixture_url("/aws/sts/expired")),
           "AWS web identity response is incomplete");
    // An Expiration that does not parse is not "never expires".
    denied(__LINE__, with_endpoint(fixture_url("/aws/sts/bad-expiration")),
           "AWS web identity Expiration is not an ISO 8601 time");
}

void web_identity_success() {
    SECTION("AWS web identity exchange");
    const TempTree tree("aws_web_identity");
    // The token file is padded; the role, token path and region come from the
    // profile, and no session name is set.
    const std::string token_path = tree.write("token", "  fixture-token\n");
    const std::string config_path =
        tree.write("config", "[default]\nrole_arn = arn:aws:iam::123456789012:role/karu\n"
                             "web_identity_token_file = " +
                                 token_path + "\nregion = us-east-2\n");
    ConfigBuilder from_profile = empty_builder();
    OK(from_profile.set("AWS_CONFIG_FILE", config_path.c_str()));
    OK(from_profile.set("AWS_STS_ENDPOINT", fixture_url("/aws/sts/ok").c_str()));
    // The failure cases above posted AssumeRole forms here too.
    reset_fixture_requests(__LINE__);
    auto generated = load(from_profile);
    expect_credentials(__LINE__, generated, "ASIASTSFIXTURE", "sts-secret", "sts-session",
                       "us-east-2");
    if (generated)
        OK(generated->expires_at > static_cast<std::int64_t>(std::time(nullptr)));

    const std::string after_generated = fixture_request_body(__LINE__, "/_requests");
    contains(__LINE__, after_generated, "Action=AssumeRoleWithWebIdentity&Version=2011-06-15");
    lacks(__LINE__, after_generated, "RoleSessionName=karu-test-session");
    // The padding in the token file must not reach the wire.
    contains(__LINE__, after_generated, "WebIdentityToken=fixture-token");
    lacks(__LINE__, after_generated, "WebIdentityToken=%20%20fixture-token");
    const std::size_t name_start = after_generated.rfind("RoleSessionName=karu-");
    if (name_start == std::string::npos) {
        fail(__LINE__, "the fixture never saw a generated role session name");
    } else {
        const std::size_t digits = name_start + std::string_view("RoleSessionName=karu-").size();
        const std::size_t end = after_generated.find('&', digits);
        const std::string suffix = after_generated.substr(
            digits, end == std::string::npos ? std::string::npos : end - digits);
        // The generated name is "karu-" plus the current epoch second.
        OK(!suffix.empty());
        OK(suffix.find_first_not_of("0123456789") == std::string::npos);
        if (!suffix.empty() && suffix.find_first_not_of("0123456789") == std::string::npos) {
            const std::int64_t stamp = std::stoll(suffix);
            OK(std::llabs(stamp - static_cast<std::int64_t>(std::time(nullptr))) < 300);
        }
    }

    // No profile at all, an explicit session name, and a role whose '+' and '/'
    // must reach the wire percent-encoded.
    const std::string plain_token = tree.write("plain-token", "fixture-token");
    ConfigBuilder from_options = empty_builder();
    OK(from_options.set("AWS_ROLE_ARN", "arn:aws:iam::123456789012:role/karu+slash/path"));
    OK(from_options.set("AWS_WEB_IDENTITY_TOKEN_FILE", plain_token.c_str()));
    OK(from_options.set("AWS_ROLE_SESSION_NAME", "karu-test-session"));
    OK(from_options.set("AWS_STS_ENDPOINT", fixture_url("/aws/sts/ok").c_str()));
    reset_fixture_requests(__LINE__);
    auto explicit_session = load(from_options);
    // The profile region is empty, so the success path assigns "" over whatever
    // the exchange produced.
    expect_credentials(__LINE__, explicit_session, "ASIASTSFIXTURE", "sts-secret", "sts-session",
                       "");
    if (explicit_session)
        OK(explicit_session->expires_at > static_cast<std::int64_t>(std::time(nullptr)));

    const std::string after_explicit = fixture_request_body(__LINE__, "/_requests");
    contains(__LINE__, after_explicit, "RoleSessionName=karu-test-session");
    contains(__LINE__, after_explicit,
             "RoleArn=arn%3Aaws%3Aiam%3A%3A123456789012%3Arole%2Fkaru%2Bslash%2Fpath");
}

void container_endpoint_rules() {
    SECTION("AWS container endpoint allowlist");
    constexpr std::string_view unsafe =
        "AWS_CONTAINER_CREDENTIALS_FULL_URI must use HTTPS or a loopback, ECS or EKS host";
    // None of these opens a socket or resolves a name: the check is pure string
    // work and every input fails it.
    const auto rejected = [&](int line, const char* uri) {
        ConfigBuilder builder = empty_builder();
        if (!builder.set("AWS_CONTAINER_CREDENTIALS_FULL_URI", uri))
            fail(line, std::string("could not set the container URI to '") + uri + "'");
        denied(line, load(builder), unsafe);
    };

    rejected(__LINE__, "http://creds.example.com:8080/v2/credentials");
    // No port, and an upper-case host that must not match once lowered.
    rejected(__LINE__, "http://LOCALHOST.example.com/creds");
    // Userinfo is rejected inside the URL splitter, before the host allowlist.
    rejected(__LINE__, "http://user:pass@127.0.0.1:8080/creds");
    rejected(__LINE__, "127.0.0.1/creds");
    rejected(__LINE__, "ftp://127.0.0.1/creds");
    rejected(__LINE__, "http:///creds");
    // The authority stops at the first '/', so this bracket is never closed.
    rejected(__LINE__, "http://[::1/creds");
    // ']' is found but what follows it is not a port.
    rejected(__LINE__, "http://[::1]x:8080/creds");
    // A closing bracket at the very end of the authority, and a host that is
    // not one of the accepted literals.
    rejected(__LINE__, "http://[fe80::1]/creds");

    // The invalid header stops an accepted host before any connection.
    for (const char* uri :
         {"http://169.254.170.23/v1/credentials", "http://[fd00:ec2::23]/v1/creds",
          "http://169.254.170.2/v2/creds", "http://127.0.0.1/creds"}) {
        ConfigBuilder builder = empty_builder();
        OK(builder.set("AWS_CONTAINER_CREDENTIALS_FULL_URI", uri));
        OK(builder.set("AWS_CONTAINER_AUTHORIZATION_TOKEN", "a\nb"));
        denied(__LINE__, load(builder), "credential header is invalid");
    }

    const auto relative_rejected = [&](int line, const char* uri) {
        ConfigBuilder builder = empty_builder();
        if (!builder.set("AWS_CONTAINER_CREDENTIALS_RELATIVE_URI", uri))
            fail(line, std::string("could not set the relative container URI to '") + uri + "'");
        denied(line, load(builder), unsafe);
    };

    // The relative URI is composed onto the ECS literal and then rejected on
    // the fragment and on the userinfo respectively, so 169.254.170.2 is never
    // contacted from a unit test.
    relative_rejected(__LINE__, "/v2/credentials/abc#fragment");
    relative_rejected(__LINE__, "@evil.example");
}

void container_requests() {
    SECTION("AWS container credentials");
    const TempTree tree("aws_container");

    // https skips the host allowlist, so a host outside it fails in transport.
    // Port 9 is never listening.
    ConfigBuilder secure = empty_builder();
    OK(secure.set("AWS_CONTAINER_CREDENTIALS_FULL_URI", "https://0.0.0.0:9/creds"));
    denied_prefix(__LINE__, load(secure), "credential endpoint: ");

    // The fixture binds IPv4 only, so ::1 on its port is refused; what matters
    // is that the bracketed loopback form was accepted by the allowlist.
    ConfigBuilder bracketed = empty_builder();
    const std::string ipv6_url =
        "http://[::1]:" + std::to_string(fixture_port()) + "/aws/container/unserved";
    OK(bracketed.set("AWS_CONTAINER_CREDENTIALS_FULL_URI", ipv6_url.c_str()));
    denied_prefix(__LINE__, load(bracketed), "credential endpoint: ");

    // "LOCALHOST" matches the allowlist only after lowering. Port 9 is refused on
    // both ::1 and 127.0.0.1, so the failure is immediate however it resolves.
    ConfigBuilder named_loopback = empty_builder();
    OK(named_loopback.set("AWS_CONTAINER_CREDENTIALS_FULL_URI", "http://LOCALHOST:9/creds"));
    denied_prefix(__LINE__, load(named_loopback), "credential endpoint: ");

    ConfigBuilder unreachable = empty_builder();
    OK(unreachable.set("AWS_CONTAINER_CREDENTIALS_FULL_URI", "http://127.0.0.1:9/creds"));
    auto refused = load(unreachable);
    denied_prefix(__LINE__, refused, "credential endpoint: ");
    if (!refused)
        lacks(__LINE__, refused.error().message, "AWS container credentials endpoint returned");

    // The token file is padded, so the Authorization header only matches once
    // it has been trimmed.
    const std::string token_path = tree.write("container-token", "  Bearer fixture-token\n");
    ConfigBuilder from_file = empty_builder();
    OK(from_file.set("AWS_CONTAINER_CREDENTIALS_FULL_URI",
                     fixture_url("/aws/container/ok").c_str()));
    OK(from_file.set("AWS_CONTAINER_AUTHORIZATION_TOKEN_FILE", token_path.c_str()));
    // Both requests send the same header, so each log is read on its own.
    reset_fixture_requests(__LINE__);
    auto with_token = load(from_file);
    expect_credentials(__LINE__, with_token, "ASIACONTAINER", "container-secret", "container-token",
                       "");
    if (with_token)
        OK(with_token->expires_at > static_cast<std::int64_t>(std::time(nullptr)));
    const std::string after_file_token = fixture_request_body(__LINE__, "/_requests");
    contains(__LINE__, after_file_token, "\"authorization\": \"Bearer fixture-token\"");
    lacks(__LINE__, after_file_token, "  Bearer fixture-token");

    // The file is renewed while the container runs, so it wins over the variable.
    ConfigBuilder both_tokens = empty_builder();
    OK(both_tokens.set("AWS_CONTAINER_CREDENTIALS_FULL_URI",
                       fixture_url("/aws/container/ok").c_str()));
    OK(both_tokens.set("AWS_CONTAINER_AUTHORIZATION_TOKEN", "Bearer direct-token"));
    OK(both_tokens.set("AWS_CONTAINER_AUTHORIZATION_TOKEN_FILE", token_path.c_str()));
    reset_fixture_requests(__LINE__);
    expect_credentials(__LINE__, load(both_tokens), "ASIACONTAINER", "container-secret",
                       "container-token", "");
    EQS(request_field(last_request("/aws/container/ok"), "authorization"), "Bearer fixture-token");

    // A token for this path replaces the file that the container set.
    OK(both_tokens.set_path("/vsis3/bucket", "AWS_CONTAINER_AUTHORIZATION_TOKEN",
                            "Bearer direct-token"));
    expect_credentials(__LINE__, load(both_tokens), "ASIACONTAINER", "container-secret",
                       "container-token", "");
    EQS(request_field(last_request("/aws/container/ok"), "authorization"), "Bearer direct-token");

    // The same rule picks the endpoint. This relative URI is not a valid one.
    ConfigBuilder both_endpoints = empty_builder();
    OK(both_endpoints.set("AWS_CONTAINER_CREDENTIALS_RELATIVE_URI", "/creds#fragment"));
    OK(both_endpoints.set("AWS_CONTAINER_CREDENTIALS_FULL_URI",
                          fixture_url("/aws/container/ok").c_str()));
    denied_prefix(__LINE__, load(both_endpoints), "AWS_CONTAINER_CREDENTIALS_FULL_URI must use");
    OK(both_endpoints.set_path("/vsis3/bucket", "AWS_CONTAINER_CREDENTIALS_FULL_URI",
                               fixture_url("/aws/container/ok").c_str()));
    expect_credentials(__LINE__, load(both_endpoints), "ASIACONTAINER", "container-secret",
                       "container-token", "");

    ConfigBuilder absent_token_file = empty_builder();
    OK(absent_token_file.set("AWS_CONTAINER_CREDENTIALS_FULL_URI", "http://127.0.0.1:9/creds"));
    const std::string absent_token = tree.absent("absent-container-token");
    OK(absent_token_file.set("AWS_CONTAINER_AUTHORIZATION_TOKEN_FILE", absent_token.c_str()));
    denied(__LINE__, load(absent_token_file),
           "AWS container authorization token: cannot open '" + absent_token + "'");

    const std::string huge_token = tree.write("huge-token", std::string((1u << 20) + 1, 'A'));
    ConfigBuilder oversize_token = empty_builder();
    OK(oversize_token.set("AWS_CONTAINER_CREDENTIALS_FULL_URI", "http://127.0.0.1:9/creds"));
    OK(oversize_token.set("AWS_CONTAINER_AUTHORIZATION_TOKEN_FILE", huge_token.c_str()));
    denied(__LINE__, load(oversize_token), "AWS container authorization token: file exceeds 1 MiB");

    // A direct token is not trimmed, so an embedded CRLF reaches the header
    // builder. It must be refused before the request goes out.
    ConfigBuilder injected = empty_builder();
    OK(injected.set("AWS_CONTAINER_CREDENTIALS_FULL_URI", "http://127.0.0.1:9/creds"));
    OK(injected.set("AWS_CONTAINER_AUTHORIZATION_TOKEN", "Bearer x\r\nX-Injected: y"));
    denied(__LINE__, load(injected), "credential header is invalid");

    const auto anonymous = [&](int line, const std::string& route) {
        ConfigBuilder builder = empty_builder();
        if (!builder.set("AWS_CONTAINER_CREDENTIALS_FULL_URI", fixture_url(route).c_str()))
            fail(line, "could not set the container URI");
        return load(builder);
    };

    // No authorization option at all, and the fixture spells the token
    // "SessionToken".
    auto unauthenticated = anonymous(__LINE__, "/aws/container/session-token-field");
    expect_credentials(__LINE__, unauthenticated, "ASIACONTAINER", "container-secret",
                       "container-session-token", "");
    if (unauthenticated)
        OK(unauthenticated->expires_at > static_cast<std::int64_t>(std::time(nullptr)));

    denied(__LINE__, anonymous(__LINE__, "/aws/container/denied"),
           "AWS container credentials endpoint returned HTTP 401: not authorized");
    // The status check is a 2xx range test, so a redirect is a failure too and
    // no Location is followed.
    denied(__LINE__, anonymous(__LINE__, "/status/301"),
           "AWS container credentials endpoint returned HTTP 301");

    // No fields at all, then a document missing only the token.
    denied(__LINE__, anonymous(__LINE__, "/oauth/no-token"),
           "AWS container credentials are incomplete");
    denied(__LINE__, anonymous(__LINE__, "/aws/container/incomplete"),
           "AWS container credentials are incomplete");
    // Every string is present here; only the expiry check can reject it.
    denied(__LINE__, anonymous(__LINE__, "/aws/container/expired"),
           "AWS container credentials are incomplete");
}

void instance_metadata_gate() {
    SECTION("AWS instance metadata gate");
    // The elapsed-time check catches a change that would probe 169.254.169.254.
    const ConfigBuilder nothing = empty_builder();
    const auto started = std::chrono::steady_clock::now();
    auto anonymous = load(nothing);
    const auto elapsed = std::chrono::steady_clock::now() - started;
    expect_credentials(__LINE__, anonymous, "", "", "", "");
    if (anonymous) {
        EQS(anonymous->bearer_token, "");
        EQ(anonymous->expires_at, 0);
    }
    OK(elapsed < std::chrono::seconds(1));

    // AWS_EC2_METADATA_DISABLED=NO is absent: it would dial the link-local address.
    const char* const disabled[] = {"YES", "true", "ON", "1"};
    const char* const timeouts[] = {"60", "1"};
    for (const char* value : disabled) {
        for (const char* timeout : timeouts) {
            ConfigBuilder builder = empty_builder();
            OK(builder.set("AWS_EC2_METADATA_DISABLED", value));
            OK(builder.set("AWS_METADATA_SERVICE_TIMEOUT", timeout));
            const auto gate_started = std::chrono::steady_clock::now();
            expect_credentials(__LINE__, load(builder), "", "", "", "");
            OK(std::chrono::steady_clock::now() - gate_started < std::chrono::seconds(1));
        }
    }

    // The fixture stands in for the link-local service.
    ConfigBuilder metadata = empty_builder();
    OK(metadata.set("AWS_EC2_METADATA_DISABLED", "NO"));
    const auto load_from = [&](const char* route) {
        return backends::load_aws_credentials(must_freeze(metadata), "/vsis3/bucket/key",
                                              fixture_url(route));
    };
    denied(__LINE__, load_from("/imds-without-role"),
           "no AWS credentials (AWS profile 'default' was not found; IMDS role request returned "
           "HTTP 404); set AWS_ACCESS_KEY_ID and AWS_SECRET_ACCESS_KEY, install a custom provider, "
           "or set AWS_NO_SIGN_REQUEST=YES for a public object");

    auto instance = load_from("/imds");
    expect_credentials(__LINE__, instance, "ASIAINSTANCE", "instance-secret", "instance-token", "");
    if (instance)
        OK(instance->expires_at > static_cast<std::int64_t>(std::time(nullptr)));
}

void session_token_scope() {
    SECTION("AWS session token scope");
    // Keys for one bucket do not take the token of the client-wide keys.
    ConfigBuilder builder = empty_builder();
    OK(builder.set("AWS_ACCESS_KEY_ID", "ASIAWIDE"));
    OK(builder.set("AWS_SECRET_ACCESS_KEY", "wide-secret"));
    OK(builder.set("AWS_SESSION_TOKEN", "wide-token"));
    OK(builder.set_path("/vsis3/bucket", "AWS_ACCESS_KEY_ID", "AKIABUCKET"));
    OK(builder.set_path("/vsis3/bucket", "AWS_SECRET_ACCESS_KEY", "bucket-secret"));
    expect_credentials(__LINE__, load(builder), "AKIABUCKET", "bucket-secret", "", "");
    auto elsewhere = backends::load_aws_credentials(must_freeze(builder), "/vsis3/other/key");
    expect_credentials(__LINE__, elsewhere, "ASIAWIDE", "wide-secret", "wide-token", "");
    // A token set for the bucket belongs to its keys, and so does a renewed one.
    OK(builder.set_path("/vsis3/bucket/key", "AWS_SESSION_TOKEN", "bucket-token"));
    expect_credentials(__LINE__, load(builder), "AKIABUCKET", "bucket-secret", "bucket-token", "");

    // Either half of the keys decides whether the token goes with them.
    ConfigBuilder secret = empty_builder();
    OK(secret.set("AWS_ACCESS_KEY_ID", "AKIAWIDE"));
    OK(secret.set("AWS_SESSION_TOKEN", "wide-token"));
    OK(secret.set_path("/vsis3/bucket", "AWS_SECRET_ACCESS_KEY", "bucket-secret"));
    expect_credentials(__LINE__, load(secret), "AKIAWIDE", "bucket-secret", "", "");
}

void unreadable_default_files() {
#ifndef _WIN32
    SECTION("default files of another user");
    if (::geteuid() == 0) {
        std::printf("  skipped: root can read every file\n");
        return;
    }
    const TempTree tree("aws_unreadable");
    const std::string credentials = tree.write(".aws/credentials", "[default]\n");
    const std::string directory = tree.root() + "/.aws";
    std::vector<std::unique_ptr<ScopedEnvironment>> overrides;
    config_options::for_each_environment([&](const char* name) {
        overrides.push_back(std::make_unique<ScopedEnvironment>(name, nullptr));
    });
    overrides.push_back(std::make_unique<ScopedEnvironment>("HOME", tree.root().c_str()));
    ConfigBuilder builder(true);
    OK(builder.set("AWS_EC2_METADATA_DISABLED", "YES"));

    // Neither a file nor a directory that this user cannot open ends the chain.
    EQ(::chmod(credentials.c_str(), 0), 0);
    expect_credentials(__LINE__, load(builder), "", "", "", "");
    EQ(::chmod(directory.c_str(), 0), 0);
    expect_credentials(__LINE__, load(builder), "", "", "", "");
    EQ(::chmod(directory.c_str(), 0700), 0);

    // A file that the user named does.
    OK(builder.set("AWS_SHARED_CREDENTIALS_FILE", credentials.c_str()));
    denied_prefix(__LINE__, load(builder), "AWS shared credentials: cannot open '");
    EQ(::chmod(credentials.c_str(), 0600), 0);
#endif
}

void sts_endpoints() {
    SECTION("AWS STS endpoints");
    const TempTree tree("aws_sts");
    const std::string token = tree.write("token", "fixture-token\n");
    // The proxy sees the host of the endpoint and refuses the tunnel.
    const auto host_for = [&](const char* region) {
        ConfigBuilder builder = empty_builder();
        OK(builder.set("AWS_ROLE_ARN", "arn:aws:iam::123456789012:role/karu"));
        OK(builder.set("AWS_WEB_IDENTITY_TOKEN_FILE", token.c_str()));
        OK(builder.set("KARU_HTTP_PROXY", fixture_url("").c_str()));
        if (region != nullptr)
            OK(builder.set("AWS_REGION", region));
        reset_fixture_requests(__LINE__);
        denied_prefix(__LINE__, load(builder), "credential endpoint: ");
        return fixture_request_body(__LINE__, "/_requests");
    };
    const ScopedEnvironment lower_bypass{"no_proxy", nullptr};
    const ScopedEnvironment upper_bypass{"NO_PROXY", nullptr};
    contains(__LINE__, host_for(nullptr), "\"path\": \"sts.amazonaws.com:443\"");
    contains(__LINE__, host_for("eu-south-2"), "\"path\": \"sts.eu-south-2.amazonaws.com:443\"");
    contains(__LINE__, host_for("cn-north-1"), "\"path\": \"sts.cn-north-1.amazonaws.com.cn:443\"");
}

void web_identity_token_path_expansion() {
    SECTION("AWS web identity token path expansion");
    const TempTree tree("aws_tilde");
    // Only ConfigBuilder(true) fills the home directory. It samples the environment
    // in its constructor, so every option it reads is unset before it is built.
    std::vector<std::unique_ptr<ScopedEnvironment>> overrides;
    config_options::for_each_environment([&](const char* name) {
        overrides.push_back(std::make_unique<ScopedEnvironment>(name, nullptr));
    });
    for (const char* name : {"XDG_CACHE_HOME", "APPDATA"})
        overrides.push_back(std::make_unique<ScopedEnvironment>(name, nullptr));
    // POSIX reads HOME, Windows reads USERPROFILE; setting both keeps the
    // expansion pointed at the temporary tree everywhere.
    overrides.push_back(std::make_unique<ScopedEnvironment>("HOME", tree.root().c_str()));
    overrides.push_back(std::make_unique<ScopedEnvironment>("USERPROFILE", tree.root().c_str()));

    ConfigBuilder builder(true);
    OK(builder.set("AWS_ROLE_ARN", "arn:aws:iam::123456789012:role/karu"));
    OK(builder.set("AWS_WEB_IDENTITY_TOKEN_FILE", "~/absent-token"));
    OK(builder.set("AWS_STS_ENDPOINT", "http://127.0.0.1:9/unused"));
    // The token read fails before any request, and before the metadata gate
    // that discover_default_credentials() would otherwise open.
    denied(__LINE__, load(builder),
           "AWS web identity token: cannot open '" + tree.root() + "/absent-token'");
}

} // namespace

void test_aws_credentials() {
    direct_keys();
    profile_files();
    profile_values();
    credential_process_cases();
    json_documents();
    web_identity_failures();
    web_identity_success();
    container_endpoint_rules();
    container_requests();
    instance_metadata_gate();
    web_identity_token_path_expansion();
    session_token_scope();
    unreadable_default_files();
    sts_endpoints();
}

} // namespace karu::test
