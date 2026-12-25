#pragma once

#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/x509v3.h>
#include <fcntl.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>

// A certificate for "localhost" that signs itself, written with its key as PEM files.
struct Certificate {
    static void need(bool condition, const char *message) {
        if (!condition)
            throw std::runtime_error(message);
    }
    // A new file that only its owner can read, whatever the umask: one of the two holds a key.
    static std::FILE *owner_file(const std::string &path) {
        const int descriptor = ::open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
        std::FILE *file = descriptor < 0 ? nullptr : ::fdopen(descriptor, "w");
        if (!file && descriptor >= 0)
            ::close(descriptor);
        return file;
    }
    std::filesystem::path directory;
    explicit Certificate(const char *subject_alt_name) {
        auto pattern = (std::filesystem::temp_directory_path() / "arbchk-tls-XXXXXX").string();
        need(::mkdtemp(pattern.data()) != nullptr, "cannot make a scratch directory");
        directory = pattern;
        EVP_PKEY *key = EVP_RSA_gen(2048);
        X509 *certificate = X509_new();
        need(key && certificate, "cannot make a key and certificate");
        X509_set_version(certificate, 2);
        ASN1_INTEGER_set(X509_get_serialNumber(certificate), 1);
        X509_gmtime_adj(X509_getm_notBefore(certificate), -3600);
        X509_gmtime_adj(X509_getm_notAfter(certificate), 3600);
        X509_set_pubkey(certificate, key);
        X509_NAME *name = X509_get_subject_name(certificate);
        X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC,
                                   reinterpret_cast<const unsigned char *>("localhost"), -1, -1, 0);
        X509_set_issuer_name(certificate, name);
        X509V3_CTX context;
        X509V3_set_ctx_nodb(&context);
        X509V3_set_ctx(&context, certificate, certificate, nullptr, nullptr, 0);
        for (const auto &[kind, value] : {std::pair{NID_subject_alt_name, subject_alt_name},
                                          std::pair{NID_basic_constraints, "critical,CA:TRUE"}}) {
            X509_EXTENSION *extension = X509V3_EXT_conf_nid(nullptr, &context, kind, value);
            need(extension != nullptr, "cannot add a certificate extension");
            X509_add_ext(certificate, extension, -1);
            X509_EXTENSION_free(extension);
        }
        need(X509_sign(certificate, key, EVP_sha256()) > 0, "cannot sign the certificate");
        std::FILE *file = owner_file(cert());
        need(file && PEM_write_X509(file, certificate) == 1, "cannot write the certificate");
        std::fclose(file);
        file = owner_file(key_file());
        need(file && PEM_write_PrivateKey(file, key, nullptr, nullptr, 0, nullptr, nullptr) == 1,
             "cannot write the key");
        std::fclose(file);
        X509_free(certificate);
        EVP_PKEY_free(key);
    }
    ~Certificate() {
        std::error_code ignored;
        std::filesystem::remove_all(directory, ignored);
    }
    std::string cert() const {
        return (directory / "cert.pem").string();
    }
    std::string key_file() const {
        return (directory / "key.pem").string();
    }
};
