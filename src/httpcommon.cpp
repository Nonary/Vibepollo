/**
 * @file src/httpcommon.cpp
 * @brief Definitions for common HTTP.
 */
#define BOOST_BIND_GLOBAL_PLACEHOLDERS

// standard includes
#include <atomic>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <mutex>
#include "display_target_lease.h"
#include <optional>
#include <string>
#include <utility>

// lib includes
#include <boost/asio/ssl/context.hpp>
#include <boost/asio/ssl/context_base.hpp>
#include <boost/property_tree/json_parser.hpp>
#include <boost/property_tree/ptree.hpp>
#include <boost/property_tree/xml_parser.hpp>
#include <curl/curl.h>
#include <Simple-Web-Server/server_http.hpp>
#include <Simple-Web-Server/server_https.hpp>

// local includes
#include "config.h"
#include "crypto.h"
#include "file_handler.h"
#include "httpcommon.h"
#include "http_policy.h"
#include "logging.h"
#include "network.h"
#include "nvhttp.h"
#include "platform/common.h"
#include "process.h"
#include "rtsp.h"
#include "state_storage.h"
#include "utility.h"

#ifdef _WIN32
  #include <wincrypt.h>
  #include <Windows.h>
#endif

namespace {
  std::once_flag curl_global_once;

  void ensure_curl_global_init() {
    std::call_once(curl_global_once, []() {
      curl_global_init(CURL_GLOBAL_DEFAULT);
      std::atexit(curl_global_cleanup);
    });
  }

#ifdef _WIN32
  std::once_flag windows_ca_once;
  std::string windows_ca_bundle;
  bool windows_ca_loaded = false;
  std::size_t windows_ca_count = 0;

  void append_pem_chunk(const char *data, DWORD length) {
    if (!data || length == 0) {
      return;
    }
    std::string chunk(data, data + length);
    if (!chunk.empty() && chunk.back() == '\0') {
      chunk.pop_back();
    }
    if (chunk.empty()) {
      return;
    }
    windows_ca_bundle.append(chunk);
    if (!windows_ca_bundle.empty() && windows_ca_bundle.back() != '\n') {
      windows_ca_bundle.push_back('\n');
    }
  }

  bool populate_from_store(DWORD flags) {
    HCERTSTORE store = CertOpenStore(
      CERT_STORE_PROV_SYSTEM_W,
      0,
      static_cast<HCRYPTPROV_LEGACY>(0),
      flags | CERT_STORE_READONLY_FLAG,
      L"ROOT"
    );
    if (!store) {
      BOOST_LOG(error) << "CertOpenStore failed for flags " << flags << " error " << GetLastError();
      return false;
    }

    std::size_t added = 0;
    PCCERT_CONTEXT ctx = nullptr;
    while ((ctx = CertEnumCertificatesInStore(store, ctx)) != nullptr) {
      DWORD out_len = 0;
      if (!CryptBinaryToStringA(ctx->pbCertEncoded, ctx->cbCertEncoded, CRYPT_STRING_BASE64HEADER, nullptr, &out_len)) {
        continue;
      }
      std::string buffer(out_len, '\0');
      if (!CryptBinaryToStringA(ctx->pbCertEncoded, ctx->cbCertEncoded, CRYPT_STRING_BASE64HEADER, buffer.data(), &out_len)) {
        continue;
      }
      append_pem_chunk(buffer.data(), out_len);
      ++added;
    }
    CertCloseStore(store, 0);
    if (added > 0) {
      windows_ca_count += added;
      BOOST_LOG(debug) << "Loaded " << added << " certificates from Windows store flags " << flags;
    }
    return added > 0;
  }

  void load_windows_root_store() {
    windows_ca_bundle.clear();
    windows_ca_count = 0;
    bool loaded_machine = populate_from_store(CERT_SYSTEM_STORE_LOCAL_MACHINE);
    bool loaded_user = populate_from_store(CERT_SYSTEM_STORE_CURRENT_USER);
    windows_ca_loaded = loaded_machine || loaded_user;

    if (windows_ca_loaded) {
      BOOST_LOG(info) << "Loaded " << windows_ca_count << " Windows root certificates (machine="
                      << (loaded_machine ? "yes" : "no") << ", user=" << (loaded_user ? "yes" : "no") << ')';
    } else {
      BOOST_LOG(error) << "Unable to load certificates from any Windows ROOT store. Last error " << GetLastError();
    }
  }

  std::optional<std::string> windows_ca_file_path() {
    static std::once_flag write_once;
    static std::optional<std::string> path;
    std::call_once(write_once, []() {
      if (!windows_ca_loaded) {
        return;
      }
      try {
        auto temp = std::filesystem::temp_directory_path() / "sunshine-ca-bundle.pem";
        std::ofstream out(temp, std::ios::binary | std::ios::trunc);
        out.write(windows_ca_bundle.data(), static_cast<std::streamsize>(windows_ca_bundle.size()));
        if (out && out.good()) {
          path = temp.string();
          BOOST_LOG(debug) << "Persisted Windows CA bundle to " << *path;
        }
      } catch (const std::exception &ex) {
        BOOST_LOG(error) << "Failed to persist Windows CA bundle: " << ex.what();
      }
    });
    return path;
  }
#endif

  bool apply_default_ca_store(CURL *curl) {
    if (!curl) {
      return false;
    }
#if defined(_WIN32)
    std::call_once(windows_ca_once, load_windows_root_store);

  #if defined(CURLOPT_SSL_OPTIONS) && defined(CURLSSLOPT_NATIVE_CA)
    CURLcode native_res = curl_easy_setopt(curl, CURLOPT_SSL_OPTIONS, CURLSSLOPT_NATIVE_CA);
    if (native_res == CURLE_OK) {
      return true;
    }
  #endif

    if (!windows_ca_loaded) {
      BOOST_LOG(warning) << "Windows root certificate bundle not available for HTTPS requests";
      return false;
    }

  #if defined(CURLOPT_CAINFO_BLOB)
    curl_blob blob;
    blob.data = const_cast<char *>(windows_ca_bundle.data());
    blob.len = windows_ca_bundle.size();
    blob.flags = CURL_BLOB_COPY;
    CURLcode blob_res = curl_easy_setopt(curl, CURLOPT_CAINFO_BLOB, &blob);
    if (blob_res == CURLE_OK) {
      return true;
    }
    BOOST_LOG(error) << "CURLOPT_CAINFO_BLOB failed, code " << blob_res;
  #endif

    if (auto file_path = windows_ca_file_path()) {
      CURLcode file_res = curl_easy_setopt(curl, CURLOPT_CAINFO, file_path->c_str());
      if (file_res == CURLE_OK) {
        return true;
      }
      BOOST_LOG(error) << "CURLOPT_CAINFO failed for " << *file_path << ", code " << file_res;
    }
    BOOST_LOG(error) << "Failed to supply CA bundle to libcurl for HTTPS";
    return false;
#else
    (void) curl;
    return true;
#endif
  }
}  // namespace

namespace http {
  using namespace std::literals;
  namespace fs = std::filesystem;
  namespace pt = boost::property_tree;

  int reload_user_creds(const std::string &file);

  std::string unique_id;
  uuid_util::uuid_t uuid;
  net::net_e origin_web_ui_allowed;

  namespace {
    enum class bootstrap_phase_e { initializing, awaiting_tls, ready };
    std::atomic<bootstrap_phase_e> bootstrap_phase {bootstrap_phase_e::ready};

    bool pairing_state_committed(statefile::pairing_initialization_e result) {
      return result == statefile::pairing_initialization_e::initialized ||
             result == statefile::pairing_initialization_e::already_initialized;
    }

    bool configured_tls_material_present() {
      // A dangling link may also be part of a profile being restored.
      return fs::exists(fs::symlink_status(config::nvhttp.pkey)) ||
             fs::exists(fs::symlink_status(config::nvhttp.cert));
    }

    bool valid_tls_pair(const std::string &key, const std::string &cert) {
      boost::asio::ssl::context tls {boost::asio::ssl::context::tls_server};
      tls.use_certificate_chain_file(cert);
      tls.use_private_key_file(key, boost::asio::ssl::context::pem);
      return SSL_CTX_check_private_key(tls.native_handle()) == 1;
    }

    struct bootstrap_files_t {
      explicit bootstrap_files_t(const std::string &suffix = ".bootstrap-" + uuid_util::uuid_t::generate().string()):
          staged_key(config::nvhttp.pkey + suffix), staged_cert(config::nvhttp.cert + suffix) {}

      const std::string staged_key;
      const std::string staged_cert;
      crypto::sha256_t key_hash {};
      std::string certificate;
    };

    // Keep both staging names across shutdown if publication stopped after
    // the key. The surviving hard link identifies our own unfinished pair.
    void discard_bootstrap_files(std::optional<bootstrap_files_t> &pending) {
      if (!pending) return;
      std::error_code ec;
      fs::remove(pending->staged_key, ec);
      fs::remove(pending->staged_cert, ec);
      pending.reset();
    }

    void recover_bootstrap_files(std::optional<bootstrap_files_t> &pending) {
      const fs::path key = config::nvhttp.pkey;
      if (!fs::is_regular_file(fs::symlink_status(key)) || fs::hard_link_count(key) < 2) return;
      const auto name = key.filename().string();
      for (const auto &entry : fs::directory_iterator(key.parent_path())) {
        const auto candidate = entry.path().filename().string();
        if (!candidate.starts_with(name + ".bootstrap-") || !fs::is_regular_file(entry.symlink_status()) ||
            !fs::equivalent(entry.path(), key)) continue;
        const auto suffix = candidate.substr(name.size());
        const auto cert = config::nvhttp.cert + suffix;
        if (!fs::is_regular_file(fs::symlink_status(cert)) || !valid_tls_pair(config::nvhttp.pkey, cert)) continue;
        const auto key_bytes = file_handler::read_file(config::nvhttp.pkey.c_str());
        const auto certificate = file_handler::read_file(cert.c_str());
        if (key_bytes.empty() || certificate.empty()) return;
        auto &files = pending.emplace(suffix);
        files.key_hash = crypto::hash(key_bytes);
        files.certificate = certificate;
        return;
      }
    }

    bool publish_bootstrap_credentials(std::optional<bootstrap_files_t> &pending) {
      const auto &key = config::nvhttp.pkey;
      const auto &cert = config::nvhttp.cert;
      // Finish both private files before making either visible. A link in
      // the same directory publishes a complete file only if the name is
      // still free, even if a restore races the last presence check.
      const auto publish = [](const std::string &source, const std::string &target) {
        std::error_code ec;
        fs::create_hard_link(source, target, ec);
        if (ec && ec != std::errc::file_exists) {
          throw fs::filesystem_error("Could not publish bootstrap credentials", target, ec);
        }
        return !ec;
      };
      if (!pending) {
        auto &files = pending.emplace();
        auto discard = util::fail_guard([&] { discard_bootstrap_files(pending); });
        if (create_creds(files.staged_key, files.staged_cert)) return false;
        const auto key_bytes = file_handler::read_file(files.staged_key.c_str());
        files.certificate = file_handler::read_file(files.staged_cert.c_str());
        if (key_bytes.empty() || files.certificate.empty()) return false;
        files.key_hash = crypto::hash(key_bytes);
        if (configured_tls_material_present() || !publish(files.staged_key, key)) return true;
        discard.disable();
      } else if (file_handler::read_file(pending->staged_cert.c_str()) != pending->certificate) {
        if (file_handler::write_file(pending->staged_cert.c_str(), pending->certificate)) return false;
        fs::permissions(pending->staged_cert, fs::perms::owner_read | fs::perms::owner_write);
      }

      // If the directory became read-only after publishing the key, resume
      // only for that unchanged key. A competing certificate goes through
      // the same TLS validation as one we published ourselves.
      if (!fs::is_regular_file(fs::symlink_status(key)) ||
          crypto::hash(file_handler::read_file(key.c_str())) != pending->key_hash) return false;
      publish(pending->staged_cert, cert);
      return true;
    }
  }

#ifdef _WIN32
  namespace { std::mutex shared_guid_mutex; std::string shared_virtual_display_guid; }
  std::string shared_virtual_display_guid_snapshot() {
    std::lock_guard lock{shared_guid_mutex};return shared_virtual_display_guid;
  }
  bool set_shared_virtual_display_guid(std::string value) {
    // The provisional core borrower is installed before its native probe. This
    // same admission gate excludes A-to-B and equal-string ABA owner changes
    // throughout observation, publication and every retained capture reference.
    auto mutation=display_target::leases().begin_mutation();if(!mutation)return false;
    std::lock_guard lock{shared_guid_mutex};shared_virtual_display_guid=std::move(value);return true;
  }
#endif

  int init() {
    ensure_curl_global_init();
    bool clean_slate = config::sunshine.flags[config::flag::FRESH_STATE];
    origin_web_ui_allowed = net::from_enum_string(config::nvhttp.origin_web_ui_allowed);

    if (clean_slate) {
      uuid = uuid_util::uuid_t::generate();
      unique_id = uuid.string();
      auto dir = std::filesystem::temp_directory_path() / "Sunshine"sv;
      config::nvhttp.cert = (dir / ("cert-"s + unique_id)).string();
      config::nvhttp.pkey = (dir / ("pkey-"s + unique_id)).string();
    }

    // Credential inspection precedes nvhttp pairing-state startup. Restore its
    // snapshot here, before malformed state could abort startup or enable setup.
    if (!clean_slate && !statefile::recover_credentials(config::sunshine.credentials_file)) {
      BOOST_LOG(error) << "Credential state and its recovery copy are unavailable; refusing credential setup.";
      return -1;
    }
    switch (user_creds_state(config::sunshine.credentials_file)) {
      case creds_state::missing_file:
        BOOST_LOG(info) << "Use the configuration API to set your new username and password before getting started";
        break;
      case creds_state::missing_fields:
        BOOST_LOG(warning) << "Credential file is missing required fields; use the configuration API to set your username and password: "
                           << config::sunshine.credentials_file;
        break;
      case creds_state::configured:
        if (reload_user_creds(config::sunshine.credentials_file)) {
          return -1;
        }
        break;
      case creds_state::unreadable:
      case creds_state::malformed:
        BOOST_LOG(error) << "Credential file cannot be used; refusing to start configuration API credential setup from "
                         << config::sunshine.credentials_file;
        return -1;
    }

    if (clean_slate) {
      return create_creds(config::nvhttp.pkey, config::nvhttp.cert);
    }

    // Use the same state selection and no-replace publication on the first
    // attempt as on retries. Finish before either listener can start, or let
    // NVHTTP resume the pending work while the configuration UI stays up.
    bootstrap_phase = bootstrap_phase_e::initializing;
    if (!finish_pairing_bootstrap()) {
      BOOST_LOG(error) << "Persistent pairing initialization is pending; NVHTTP will retry."sv;
    }
    return 0;
  }

  bool pairing_bootstrap_pending() {
    return bootstrap_phase != bootstrap_phase_e::ready;
  }

  bool finish_pairing_bootstrap() {
    static std::optional<bootstrap_files_t> pending;
    try {
      // Once we see existing TLS material, a gap between restore operations
      // must not turn the next retry into an automatic first installation.
      if (bootstrap_phase == bootstrap_phase_e::initializing && !configured_tls_material_present()) {
        discard_bootstrap_files(pending);
        const auto result = statefile::initialize_pairing_state(configured_tls_material_present);
        if (pairing_state_committed(result)) {
          if (!configured_tls_material_present() && !publish_bootstrap_credentials(pending)) return false;
        } else if (result != statefile::pairing_initialization_e::tls_present) {
          return false;
        }
      }

      bootstrap_phase = bootstrap_phase_e::awaiting_tls;
      if (!fs::exists(fs::symlink_status(config::nvhttp.cert))) {
        if (!pending) recover_bootstrap_files(pending);
        if (!pending || !publish_bootstrap_credentials(pending)) return false;
      }

      // Publish only a usable pair. Missing or inconsistent material can be
      // repaired before the next attempt without overwriting either file.
      if (!valid_tls_pair(config::nvhttp.pkey, config::nvhttp.cert)) {
        BOOST_LOG(error) << "Persistent TLS private key does not match the certificate.";
        return false;
      }
      discard_bootstrap_files(pending);
      bootstrap_phase = bootstrap_phase_e::ready;
      return true;
    } catch (const std::exception &err) {
      BOOST_LOG(error) << "Persistent TLS credentials unavailable: "sv << err.what();
      return false;
    }
  }

  void refresh_origin_acl() {
    origin_web_ui_allowed = net::from_enum_string(config::nvhttp.origin_web_ui_allowed);
  }

  int save_user_creds(const std::string &file, const std::string &username, const std::string &password, bool run_our_mouth) {
    pt::ptree outputTree;

    std::lock_guard<std::mutex> state_lock(statefile::state_mutex());

    if (fs::exists(file)) {
      try {
        pt::read_json(file, outputTree);
      } catch (std::exception &e) {
        BOOST_LOG(error) << "Couldn't read user credentials: "sv << e.what();
        return -1;
      }
    }

    auto salt = crypto::rand_alphabet(16);
    outputTree.put("username", username);
    outputTree.put("salt", salt);
    outputTree.put("password", util::hex(crypto::hash(password + salt)).to_string());
    try {
      statefile::write_json_atomic(file, outputTree);
    } catch (std::exception &e) {
      BOOST_LOG(error) << "error writing to the credentials file, perhaps try this again as an administrator? Details: "sv << e.what();
      return -1;
    }

    BOOST_LOG(info) << "New credentials have been created"sv;
    return 0;
  }

  creds_state user_creds_state(const std::string &file) {
    pt::ptree inputTree;
    std::lock_guard<std::mutex> state_lock(statefile::state_mutex());

    std::error_code ec;
    const bool exists = fs::exists(file, ec);
    if (ec) {
      BOOST_LOG(error) << "validating user credentials: unable to inspect "sv << file << ": "sv << ec.message();
      return creds_state::unreadable;
    }
    if (!exists) {
      return creds_state::missing_file;
    }
    if (!fs::is_regular_file(file, ec) || ec) {
      if (ec) {
        BOOST_LOG(error) << "validating user credentials: unable to inspect "sv << file << ": "sv << ec.message();
      } else {
        BOOST_LOG(error) << "validating user credentials: "sv << file << " is not a regular file"sv;
      }
      return creds_state::unreadable;
    }

    {
      std::ifstream probe(file, std::ios::binary);
      if (!probe.is_open()) {
        BOOST_LOG(error) << "validating user credentials: unable to open "sv << file;
        return creds_state::unreadable;
      }
    }

    try {
      pt::read_json(file, inputTree);
    } catch (const pt::json_parser::json_parser_error &e) {
      BOOST_LOG(error) << "validating user credentials: malformed JSON in "sv << file << ": "sv << e.what();
      return creds_state::malformed;
    } catch (std::exception &e) {
      BOOST_LOG(error) << "validating user credentials: unable to read "sv << file << ": "sv << e.what();
      return creds_state::unreadable;
    }

    if (inputTree.find("username") == inputTree.not_found() ||
        inputTree.find("password") == inputTree.not_found() ||
        inputTree.find("salt") == inputTree.not_found()) {
      return creds_state::missing_fields;
    }

    return creds_state::configured;
  }

  int reload_user_creds(const std::string &file) {
    pt::ptree inputTree;
    std::lock_guard<std::mutex> state_lock(statefile::state_mutex());
    try {
      pt::read_json(file, inputTree);
      config::sunshine.username = inputTree.get<std::string>("username");
      config::sunshine.password = inputTree.get<std::string>("password");
      config::sunshine.salt = inputTree.get<std::string>("salt");
    } catch (std::exception &e) {
      BOOST_LOG(error) << "loading user credentials: "sv << e.what();
      return -1;
    }
    return 0;
  }

  int create_creds(const std::string &pkey, const std::string &cert) {
    fs::path pkey_path = pkey;
    fs::path cert_path = cert;

    auto creds = crypto::gen_creds("Sunshine Gamestream Host"sv, 2048);
    if (creds.x509.empty() || creds.pkey.empty()) {
      BOOST_LOG(error) << "Couldn't generate host credentials"sv;
      return -1;
    }

    auto pkey_dir = pkey_path;
    auto cert_dir = cert_path;
    pkey_dir.remove_filename();
    cert_dir.remove_filename();

    std::error_code err_code {};
    fs::create_directories(pkey_dir, err_code);
    if (err_code) {
      BOOST_LOG(error) << "Couldn't create directory ["sv << pkey_dir << "] :"sv << err_code.message();
      return -1;
    }

    fs::create_directories(cert_dir, err_code);
    if (err_code) {
      BOOST_LOG(error) << "Couldn't create directory ["sv << cert_dir << "] :"sv << err_code.message();
      return -1;
    }

    // Lock down the credentials directory (LocalSystem + Administrators only) BEFORE
    // writing the private key, so the key is created under a restrictive ACL even if
    // the installer's hardening step was skipped/failed. fs::permissions below only
    // toggles the read-only attribute on Windows and does not set an ACL.
    (void) statefile::secure_private_directory(pkey_dir.string());
    if (cert_dir != pkey_dir) {
      (void) statefile::secure_private_directory(cert_dir.string());
    }

    if (file_handler::write_file(pkey.c_str(), creds.pkey)) {
      BOOST_LOG(error) << "Couldn't open ["sv << config::nvhttp.pkey << ']';
      return -1;
    }

    if (file_handler::write_file(cert.c_str(), creds.x509)) {
      BOOST_LOG(error) << "Couldn't open ["sv << config::nvhttp.cert << ']';
      return -1;
    }

    fs::permissions(pkey_path, fs::perms::owner_read | fs::perms::owner_write, fs::perm_options::replace, err_code);

    if (err_code) {
      BOOST_LOG(error) << "Couldn't change permissions of ["sv << config::nvhttp.pkey << "] :"sv << err_code.message();
      return -1;
    }

    // Keep the certificate owner-only. Only this process reads it (clients
    // receive it during pairing), and the Linux machine host refuses to start
    // when anything under its state directory is readable by other accounts.
    fs::permissions(cert_path, fs::perms::owner_read | fs::perms::owner_write, fs::perm_options::replace, err_code);

    if (err_code) {
      BOOST_LOG(error) << "Couldn't change permissions of ["sv << config::nvhttp.cert << "] :"sv << err_code.message();
      return -1;
    }

    return 0;
  }

  bool download_file(const std::string &url, const std::string &file, long ssl_version) {
    // sonar complains about weak ssl and tls versions; however sonar cannot detect the fix
    CURL *curl = curl_easy_init();  // NOSONAR
    if (!curl) {
      BOOST_LOG(error) << "Couldn't create CURL instance";
      return false;
    }

    if (std::string file_dir = file_handler::get_parent_directory(file); !file_handler::make_directory(file_dir)) {
      BOOST_LOG(error) << "Couldn't create directory ["sv << file_dir << ']';
      curl_easy_cleanup(curl);
      return false;
    }

    FILE *fp = fopen(file.c_str(), "wb");
    if (!fp) {
      BOOST_LOG(error) << "Couldn't open ["sv << file << ']';
      curl_easy_cleanup(curl);
      return false;
    }

    // Perform the download
    curl_easy_setopt(curl, CURLOPT_SSLVERSION, ssl_version);  // NOSONAR
    configure_curl_tls(curl);
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, fwrite);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, fp);
    curl_easy_setopt(curl, CURLOPT_SSLVERSION, CURL_SSLVERSION_TLSv1_2);
#ifdef _WIN32
    curl_easy_setopt(curl, CURLOPT_SSL_OPTIONS, CURLSSLOPT_NATIVE_CA);
#endif
    CURLcode result = curl_easy_perform(curl);
    if (result != CURLE_OK) {
      BOOST_LOG(error) << "Couldn't download ["sv << url << ", code:" << result << ']';
    }
    curl_easy_cleanup(curl);
    fclose(fp);
    return result == CURLE_OK;
  }

  bool configure_curl_tls(CURL *curl) {
    if (!curl) {
      return false;
    }
    ensure_curl_global_init();
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 2L);
    bool applied = apply_default_ca_store(curl);
    if (!applied) {
      BOOST_LOG(warning) << "Proceeding with libcurl default CA configuration";
    }
    return applied;
  }

  std::string url_escape(const std::string &url) {
    char *string = curl_easy_escape(nullptr, url.c_str(), static_cast<int>(url.length()));
    std::string result(string);
    curl_free(string);
    return result;
  }

  std::string url_get_host(const std::string &url) {
    CURLU *curlu = curl_url();
    curl_url_set(curlu, CURLUPART_URL, url.c_str(), static_cast<unsigned int>(url.length()));
    char *host;
    if (curl_url_get(curlu, CURLUPART_HOST, &host, 0) != CURLUE_OK) {
      curl_url_cleanup(curlu);
      return "";
    }
    std::string result(host);
    curl_free(host);
    curl_url_cleanup(curlu);
    return result;
  }

  /**
   * @brief Escape a string for safe cookie usage, percent-encoding unsafe characters.
   * @param value The raw string to escape.
   * @return The escaped string.
   */
  std::string cookie_escape(const std::string &value) {
    char *out = curl_easy_escape(nullptr, value.c_str(), static_cast<int>(value.length()));
    std::string result;
    if (out) {
      result.assign(out);
      curl_free(out);
    }
    return result;
  }

  /**
   * @brief Decode a percent-encoded cookie string.
   * @param value The escaped cookie string.
   * @return The original unescaped string.
   */
  std::string cookie_unescape(const std::string &value) {
    int outlen = 0;
    char *out = curl_easy_unescape(nullptr, value.c_str(), static_cast<int>(value.length()), &outlen);
    std::string result;
    if (out) {
      result.assign(out, outlen);
      curl_free(out);
    }
    return result;
  }

}  // namespace http
