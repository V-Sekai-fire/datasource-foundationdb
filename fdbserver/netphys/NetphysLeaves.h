/*
 * NetphysLeaves.h -- the root and the two leaves of netphysd's WebTransport edge, minted from one fz_ca: the
 * server leaf netphysd presents and the client leaf a mutual-TLS client presents, kept in a cert dir under the
 * file names netphysd writes. netphysd's own mintLeaves moves onto this header once the edits in flight on
 * netphysd_main.cpp have landed.
 */
#ifndef FDBSERVER_NETPHYS_NETPHYSLEAVES_H
#define FDBSERVER_NETPHYS_NETPHYSLEAVES_H
#pragma once

extern "C" {
#include "fz_ca.h"
}

#include <cstdint>
#include <fstream>
#include <iterator>
#include <string>

namespace netphys {

inline constexpr const char* SERVER_LEAF_NAME = "server.fdb.fabric.internal";
inline constexpr const char* CLIENT_LEAF_NAME = "client.fdb.fabric.internal";

inline constexpr const char* ROOT_FILE = "root.pem";
inline constexpr const char* SERVER_CERTIFICATE_FILE = "server-cert.pem";
inline constexpr const char* SERVER_KEY_FILE = "server-key.pem";
inline constexpr const char* CLIENT_CERTIFICATE_FILE = "client-cert.pem";
inline constexpr const char* CLIENT_KEY_FILE = "client-key.pem";

struct LeafSet {
	std::string root;
	std::string serverCertificate;
	std::string serverKey;
	std::string clientCertificate;
	std::string clientKey;
};

inline bool issueLeaf(fz_ca* p_authority,
                      const char* p_name,
                      int64_t p_notBefore,
                      int64_t p_seconds,
                      std::string& r_certificate,
                      std::string& r_key) {
	char request[8192];
	char certificate[8192];
	char key[8192];
	fz_key* leafKey = fz_key_new();
	if (leafKey == nullptr) {
		return false;
	}
	bool issued =
	    fz_key_csr_pem(leafKey, p_name, request, sizeof request) >= 0 && fz_key_pem(leafKey, key, sizeof key) >= 0 &&
	    fz_ca_issue(p_authority, request, p_name, p_notBefore, p_seconds, certificate, sizeof certificate) >= 0;
	fz_key_free(leafKey);
	if (!issued) {
		return false;
	}
	r_certificate = certificate;
	r_key = key;
	return true;
}

inline bool mintLeafSet(fz_ca* p_authority, int64_t p_notBefore, int64_t p_seconds, LeafSet& r_leaves) {
	char root[8192];
	if (fz_ca_root_pem(p_authority, root, sizeof root) < 0) {
		return false;
	}
	r_leaves.root = root;
	return issueLeaf(
	           p_authority, SERVER_LEAF_NAME, p_notBefore, p_seconds, r_leaves.serverCertificate, r_leaves.serverKey) &&
	       issueLeaf(
	           p_authority, CLIENT_LEAF_NAME, p_notBefore, p_seconds, r_leaves.clientCertificate, r_leaves.clientKey);
}

inline bool writeLeafFile(std::string const& p_directory, const char* p_name, std::string const& p_contents) {
	std::ofstream file(p_directory + "/" + p_name, std::ios::binary);
	file.write(p_contents.data(), (std::streamsize)p_contents.size());
	return file.good();
}

inline bool readLeafFile(std::string const& p_directory, const char* p_name, std::string& r_contents) {
	std::ifstream file(p_directory + "/" + p_name, std::ios::binary);
	if (!file) {
		return false;
	}
	r_contents.assign(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
	return !r_contents.empty();
}

inline bool writeLeafSet(std::string const& p_directory, LeafSet const& p_leaves) {
	return writeLeafFile(p_directory, ROOT_FILE, p_leaves.root) &&
	       writeLeafFile(p_directory, SERVER_CERTIFICATE_FILE, p_leaves.serverCertificate) &&
	       writeLeafFile(p_directory, SERVER_KEY_FILE, p_leaves.serverKey) &&
	       writeLeafFile(p_directory, CLIENT_CERTIFICATE_FILE, p_leaves.clientCertificate) &&
	       writeLeafFile(p_directory, CLIENT_KEY_FILE, p_leaves.clientKey);
}

// The client half (root + client leaf) is what any client of netphysd needs; the server half is optional.
inline bool readClientLeaves(std::string const& p_directory, LeafSet& r_leaves) {
	return readLeafFile(p_directory, ROOT_FILE, r_leaves.root) &&
	       readLeafFile(p_directory, CLIENT_CERTIFICATE_FILE, r_leaves.clientCertificate) &&
	       readLeafFile(p_directory, CLIENT_KEY_FILE, r_leaves.clientKey);
}

inline bool readServerLeaves(std::string const& p_directory, LeafSet& r_leaves) {
	return readClientLeaves(p_directory, r_leaves) &&
	       readLeafFile(p_directory, SERVER_CERTIFICATE_FILE, r_leaves.serverCertificate) &&
	       readLeafFile(p_directory, SERVER_KEY_FILE, r_leaves.serverKey);
}

} // namespace netphys

#endif // FDBSERVER_NETPHYS_NETPHYSLEAVES_H
