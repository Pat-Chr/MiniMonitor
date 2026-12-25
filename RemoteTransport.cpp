#include "RemoteTransport.h"

#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <Windows.h>
#include <wincrypt.h>
#include <openssl/ssl.h>
#include <openssl/pem.h>
#include <openssl/ec.h>
#include <openssl/rand.h>
#include <openssl/crypto.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>
#include "readconfig.h"

#pragma comment(lib, "Crypt32.lib")
#pragma comment(lib, "Ws2_32.lib")
#pragma comment(lib, "libssl.lib")
#pragma comment(lib, "libcrypto.lib")

namespace {
constexpr size_t MaxPasswordBytes = 64 * 1024;
constexpr size_t MaxProtectedCharacters = 256 * 1024;

struct LocalBlob {
	DATA_BLOB blob{};
	bool sensitive = false;

	~LocalBlob()
	{
		if (blob.pbData) {
			if (sensitive) SecureZeroMemory(blob.pbData, blob.cbData);
			LocalFree(blob.pbData);
		}
	}
};

std::wstring WindowsError(const wchar_t* operation)
{
	const DWORD code = GetLastError();
	return std::wstring(operation) + L" failed (Windows error " + std::to_wstring(code) + L").";
}
}

namespace {
constexpr size_t MaxWirePassword = 256 * sizeof(wchar_t);
constexpr unsigned int ProtocolMagic = 0x4d4d3031;
constexpr size_t MaxClients = 16;

bool InitializeSockets(std::wstring& error)
{
	static std::once_flag once;
	static int result = WSASYSNOTREADY;
	std::call_once(once, [] { WSADATA data{}; result = WSAStartup(MAKEWORD(2, 2), &data); });
	if (result == 0) return true;
	error = L"Winsock initialization failed (" + std::to_wstring(result) + L").";
	return false;
}

std::wstring Fingerprint(X509* certificate)
{
	unsigned char digest[EVP_MAX_MD_SIZE]{};
	unsigned int length = 0;
	if (!certificate || X509_digest(certificate, EVP_sha256(), digest, &length) != 1 || length != 32)
		return {};
	constexpr wchar_t hex[] = L"0123456789ABCDEF";
	std::wstring result;
	for (unsigned int i = 0; i < length; ++i) {
		result.push_back(hex[digest[i] >> 4]);
		result.push_back(hex[digest[i] & 15]);
	}
	return result;
}

bool InstallIdentity(SSL_CTX* context, std::wstring& fingerprint, std::wstring& error)
{
	wchar_t saved[8192]{};
	GetPrivateProfileStringW(L"Server", L"Identity", L"", saved, _countof(saved), GetConfigFilePath().c_str());
	std::wstring secret;
	if (saved[0] && !Remote::UnprotectPassword(saved, secret, error)) return false;
	std::unique_ptr<X509, decltype(&X509_free)> certificate(nullptr, X509_free);
	std::unique_ptr<EVP_PKEY, decltype(&EVP_PKEY_free)> key(nullptr, EVP_PKEY_free);
	if (!secret.empty()) {
		std::string pem;
		pem.reserve(secret.size());
		for (wchar_t character : secret) {
			if (character > 127) {
				SecureZeroMemory(secret.data(), secret.size() * sizeof(wchar_t));
				if (!pem.empty()) SecureZeroMemory(pem.data(), pem.size());
				error = L"The saved server identity is invalid.";
				return false;
			}
			pem.push_back(static_cast<char>(character));
		}
		SecureZeroMemory(secret.data(), secret.size() * sizeof(wchar_t));
		std::unique_ptr<BIO, decltype(&BIO_free)> bio(BIO_new_mem_buf(pem.data(), static_cast<int>(pem.size())), BIO_free);
		if (bio) {
			certificate.reset(PEM_read_bio_X509(bio.get(), nullptr, nullptr, nullptr));
			key.reset(PEM_read_bio_PrivateKey(bio.get(), nullptr, nullptr, nullptr));
		}
		SecureZeroMemory(pem.data(), pem.size());
		if (!certificate || !key) { error = L"The saved server identity is invalid."; return false; }
	}
	else if (saved[0]) {
		error = L"The saved server identity is empty.";
		return false;
	}
	else {
		std::unique_ptr<EVP_PKEY_CTX, decltype(&EVP_PKEY_CTX_free)> generator(
			EVP_PKEY_CTX_new_id(EVP_PKEY_EC, nullptr), EVP_PKEY_CTX_free);
		EVP_PKEY* generated = nullptr;
		if (!generator || EVP_PKEY_keygen_init(generator.get()) != 1 ||
			EVP_PKEY_CTX_set_ec_paramgen_curve_nid(generator.get(), NID_X9_62_prime256v1) != 1 ||
			EVP_PKEY_keygen(generator.get(), &generated) != 1) {
			error = L"Could not create a server identity."; return false;
		}
		key.reset(generated);
		certificate.reset(X509_new());
		unsigned int serial = 0;
		if (!certificate || RAND_bytes(reinterpret_cast<unsigned char*>(&serial), sizeof(serial)) != 1 ||
			X509_set_version(certificate.get(), 2) != 1 ||
			ASN1_INTEGER_set(X509_get_serialNumber(certificate.get()), (serial & 0x7ffffffeU) + 1L) != 1 ||
			!X509_gmtime_adj(X509_getm_notBefore(certificate.get()), -60) ||
			!X509_gmtime_adj(X509_getm_notAfter(certificate.get()), 315360000L) ||
			X509_set_pubkey(certificate.get(), key.get()) != 1) {
			error = L"Could not create the server certificate."; return false;
		}
		X509_NAME* name = X509_get_subject_name(certificate.get());
		if (!name || X509_NAME_add_entry_by_txt(name, "CN", MBSTRING_ASC,
			reinterpret_cast<const unsigned char*>("MiniMonitor"), -1, -1, 0) != 1 ||
			X509_set_issuer_name(certificate.get(), name) != 1 ||
			X509_sign(certificate.get(), key.get(), EVP_sha256()) <= 0) {
			error = L"Could not sign the server certificate."; return false;
		}
		std::unique_ptr<BIO, decltype(&BIO_free)> bio(BIO_new(BIO_s_mem()), BIO_free);
		if (!bio || PEM_write_bio_X509(bio.get(), certificate.get()) != 1 ||
			PEM_write_bio_PrivateKey(bio.get(), key.get(), nullptr, nullptr, 0, nullptr, nullptr) != 1) {
			error = L"Could not encode the server identity."; return false;
		}
		char* data = nullptr;
		const long length = BIO_get_mem_data(bio.get(), &data);
		if (length <= 0 || !data) { error = L"Could not encode the server identity."; return false; }
		secret.assign(data, data + length);
		std::wstring protectedIdentity;
		const bool protectedOk = Remote::ProtectPassword(secret, protectedIdentity, error);
		SecureZeroMemory(secret.data(), secret.size() * sizeof(wchar_t));
		SecureZeroMemory(data, static_cast<size_t>(length));
		if (!protectedOk) return false;
		if (!WritePrivateProfileStringW(L"Server", L"Identity", protectedIdentity.c_str(), GetConfigFilePath().c_str())) {
			error = L"Could not save the protected server identity to config.txt."; return false;
		}
	}
	fingerprint = Fingerprint(certificate.get());
	if (fingerprint.empty() || SSL_CTX_use_certificate(context, certificate.get()) != 1 ||
		SSL_CTX_use_PrivateKey(context, key.get()) != 1 || SSL_CTX_check_private_key(context) != 1) {
		error = L"Could not load the server identity."; return false;
	}
	return true;
}

bool SetSocketTimeouts(SOCKET socket)
{
	const DWORD milliseconds = 5000;
	return setsockopt(socket, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&milliseconds), sizeof(milliseconds)) == 0 &&
		setsockopt(socket, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&milliseconds), sizeof(milliseconds)) == 0;
}

bool WriteExact(SSL* ssl, const void* data, size_t length)
{
	const auto* bytes = static_cast<const unsigned char*>(data);
	while (length) {
		size_t written = 0;
		if (SSL_write_ex(ssl, bytes, length, &written) != 1 || written == 0) return false;
		bytes += written;
		length -= written;
	}
	return true;
}

bool ReadExact(SSL* ssl, void* data, size_t length)
{
	auto* bytes = static_cast<unsigned char*>(data);
	while (length) {
		size_t read = 0;
		if (SSL_read_ex(ssl, bytes, length, &read) != 1 || read == 0) return false;
		bytes += read;
		length -= read;
	}
	return true;
}

bool ConfigureTls(SSL_CTX* context)
{
	if (!context || SSL_CTX_set_min_proto_version(context, TLS1_2_VERSION) != 1) return false;
	SSL_CTX_set_options(context, SSL_OP_NO_COMPRESSION | SSL_OP_NO_RENEGOTIATION);
	return true;
}

struct Session
{
	SOCKET socket = INVALID_SOCKET;
	std::thread thread;
	std::atomic<bool> done{ false };
};
}

namespace Remote {
struct Server::Impl {
	std::atomic<bool> running{ false };
	SOCKET listener = INVALID_SOCKET;
	SSL_CTX* context = nullptr;
	std::thread listenerThread;
	std::mutex mutex;
	std::vector<std::shared_ptr<Session>> sessions;
	std::array<unsigned char, MaxWirePassword> password{};
	size_t passwordLength = 0;
	Metrics metrics{};
	std::wstring listenerError;

	void Serve(const std::shared_ptr<Session>& session)
	{
		SSL* ssl = SSL_new(context);
		bool authenticated = false;
		if (ssl && SSL_set_fd(ssl, static_cast<int>(session->socket)) == 1 && SSL_accept(ssl) == 1) {
			unsigned int header[2]{};
			std::array<unsigned char, MaxWirePassword> supplied{};
			if (ReadExact(ssl, header, sizeof(header))) {
				const unsigned int length = ntohl(header[1]);
				if (ntohl(header[0]) == ProtocolMagic && length > 0 && length <= supplied.size() &&
					ReadExact(ssl, supplied.data(), length)) {
					authenticated = CRYPTO_memcmp(supplied.data(), password.data(), supplied.size()) == 0 &&
						length == passwordLength;
					SecureZeroMemory(supplied.data(), supplied.size());
					const unsigned char result = authenticated ? 1 : 0;
					if (!WriteExact(ssl, &result, sizeof(result))) authenticated = false;
				}
			}
		}
		if (authenticated) {
			wchar_t computer[MAX_COMPUTERNAME_LENGTH + 1]{};
			DWORD nameLength = _countof(computer);
			if (!GetComputerNameW(computer, &nameLength)) authenticated = false;
			const unsigned int bytes = htonl(nameLength * sizeof(wchar_t));
			if (authenticated && (!WriteExact(ssl, &bytes, sizeof(bytes)) ||
				!WriteExact(ssl, computer, nameLength * sizeof(wchar_t)))) authenticated = false;
		}
		while (authenticated && running.load()) {
			Metrics snapshot;
			{ std::lock_guard<std::mutex> lock(mutex); snapshot = metrics; }
			const float values[] = { snapshot.cpu, snapshot.gpu, snapshot.ram, snapshot.vram };
			unsigned int wire[4]{};
			for (int i = 0; i < 4; ++i) { std::memcpy(&wire[i], &values[i], sizeof(float)); wire[i] = htonl(wire[i]); }
			if (!WriteExact(ssl, wire, sizeof(wire))) break;
			std::this_thread::sleep_for(std::chrono::milliseconds(200));
		}
		if (!authenticated && running.load()) std::this_thread::sleep_for(std::chrono::seconds(1));
		if (ssl) SSL_free(ssl);
		{
			std::lock_guard<std::mutex> lock(mutex);
			closesocket(session->socket);
			session->socket = INVALID_SOCKET;
		}
		session->done.store(true);
	}

	void Listen()
	{
		while (running.load()) {
			fd_set readSet;
			FD_ZERO(&readSet); FD_SET(listener, &readSet);
			timeval wait{ 0, 200000 };
			const int ready = select(0, &readSet, nullptr, nullptr, &wait);
			if (ready == SOCKET_ERROR) {
				std::lock_guard<std::mutex> lock(mutex);
				listenerError = L"The LAN listener failed (Windows socket error " + std::to_wstring(WSAGetLastError()) + L").";
				running.store(false);
				break;
			}
			if (ready > 0 && running.load()) {
				SOCKET socket = accept(listener, nullptr, nullptr);
				if (socket != INVALID_SOCKET) {
					u_long blocking = 0;
					if (ioctlsocket(socket, FIONBIO, &blocking) != 0 || !SetSocketTimeouts(socket)) {
						OutputDebugStringW(L"MiniMonitor: could not configure an accepted LAN socket.\n");
						closesocket(socket);
						continue;
					}
					std::lock_guard<std::mutex> lock(mutex);
					if (running.load() && sessions.size() < MaxClients) {
						auto session = std::make_shared<Session>();
						session->socket = socket;
						sessions.push_back(session);
						session->thread = std::thread([this, session] { Serve(session); });
					}
					else closesocket(socket);
				}
			}
			std::vector<std::shared_ptr<Session>> finished;
			{
				std::lock_guard<std::mutex> lock(mutex);
				for (auto it = sessions.begin(); it != sessions.end();) {
					if ((*it)->done.load()) { finished.push_back(*it); it = sessions.erase(it); }
					else ++it;
				}
			}
			for (auto& session : finished) if (session->thread.joinable()) session->thread.join();
		}
		std::vector<std::shared_ptr<Session>> remaining;
		{
			std::lock_guard<std::mutex> lock(mutex);
			for (auto& session : sessions)
				if (session->socket != INVALID_SOCKET) shutdown(session->socket, SD_BOTH);
			remaining.swap(sessions);
		}
		for (auto& session : remaining) if (session->thread.joinable()) session->thread.join();
	}
};

struct Client::Impl {
	std::atomic<bool> stopped{ false };
	std::mutex mutex;
	SOCKET socket = INVALID_SOCKET;
	SSL_CTX* context = nullptr;
	SSL* ssl = nullptr;

	void Cleanup()
	{
		if (ssl) { SSL_free(ssl); ssl = nullptr; }
		if (context) { SSL_CTX_free(context); context = nullptr; }
		std::lock_guard<std::mutex> lock(mutex);
		if (socket != INVALID_SOCKET) { closesocket(socket); socket = INVALID_SOCKET; }
	}
};

Server::Server() : impl_(std::make_unique<Impl>()) {}
Server::~Server() { Stop(); }

bool Server::Start(unsigned short port, const std::wstring& password, std::wstring& fingerprint, std::wstring& error)
{
	Stop(); fingerprint.clear(); error.clear();
	if (!port || password.empty() || password.size() * sizeof(wchar_t) > MaxWirePassword) {
		error = L"Invalid server port or password."; return false;
	}
	if (!InitializeSockets(error)) return false;
	std::wstring identityFingerprint;
	impl_->context = SSL_CTX_new(TLS_server_method());
	if (!ConfigureTls(impl_->context) || !InstallIdentity(impl_->context, identityFingerprint, error)) {
		if (error.empty()) error = L"Could not initialize TLS.";
		Stop(); return false;
	}
	impl_->listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
	if (impl_->listener == INVALID_SOCKET) { error = L"Could not create server socket."; Stop(); return false; }
	BOOL exclusive = TRUE;
	if (setsockopt(impl_->listener, SOL_SOCKET, SO_EXCLUSIVEADDRUSE,
		reinterpret_cast<const char*>(&exclusive), sizeof(exclusive)) != 0) {
		error = L"Could not configure server socket."; Stop(); return false;
	}
	sockaddr_in address{}; address.sin_family = AF_INET; address.sin_addr.s_addr = htonl(INADDR_ANY); address.sin_port = htons(port);
	if (bind(impl_->listener, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0 ||
		listen(impl_->listener, SOMAXCONN) != 0) {
		error = L"Could not listen on the selected port (Windows socket error " + std::to_wstring(WSAGetLastError()) + L").";
		Stop(); return false;
	}
	u_long nonblocking = 1;
	if (ioctlsocket(impl_->listener, FIONBIO, &nonblocking) != 0) {
		error = L"Could not configure the LAN listener."; Stop(); return false;
	}
	{ std::lock_guard<std::mutex> lock(impl_->mutex); impl_->listenerError.clear(); }
	impl_->passwordLength = password.size() * sizeof(wchar_t);
	std::memcpy(impl_->password.data(), password.data(), impl_->passwordLength);
	impl_->running.store(true);
	impl_->listenerThread = std::thread([this] { impl_->Listen(); });
	fingerprint = std::move(identityFingerprint);
	return true;
}

void Server::Stop()
{
	impl_->running.store(false);
	if (impl_->listenerThread.joinable()) impl_->listenerThread.join();
	if (impl_->listener != INVALID_SOCKET) { closesocket(impl_->listener); impl_->listener = INVALID_SOCKET; }
	if (impl_->context) { SSL_CTX_free(impl_->context); impl_->context = nullptr; }
	SecureZeroMemory(impl_->password.data(), impl_->password.size());
	impl_->passwordLength = 0;
}

void Server::Update(const Metrics& metrics)
{
	std::lock_guard<std::mutex> lock(impl_->mutex);
	impl_->metrics = metrics;
}

std::wstring Server::TakeError()
{
	std::lock_guard<std::mutex> lock(impl_->mutex);
	std::wstring error;
	error.swap(impl_->listenerError);
	return error;
}

Client::Client() : impl_(std::make_unique<Impl>()) {}
Client::~Client() { Stop(); impl_->Cleanup(); }

bool Client::Connect(const std::wstring& host, unsigned short port, const std::wstring& password,
	const std::wstring& expectedFingerprint, std::wstring& actualFingerprint, std::wstring& computerName, std::wstring& error)
{
	actualFingerprint.clear(); computerName.clear(); error.clear(); impl_->Cleanup();
	if (impl_->stopped.load()) { error = L"Connection cancelled."; return false; }
	if (host.empty() || !port || password.empty() || password.size() * sizeof(wchar_t) > MaxWirePassword) {
		error = L"Invalid server address or password."; return false;
	}
	if (!InitializeSockets(error)) return false;
	ADDRINFOEXW hints{}; hints.ai_family = AF_UNSPEC; hints.ai_socktype = SOCK_STREAM; hints.ai_protocol = IPPROTO_TCP;
	ADDRINFOEXW* addresses = nullptr;
	OVERLAPPED overlapped{}; overlapped.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
	if (!overlapped.hEvent) { error = L"Could not initialize address lookup."; return false; }
	HANDLE cancel = nullptr;
	const std::wstring service = std::to_wstring(port);
	int lookup = GetAddrInfoExW(host.c_str(), service.c_str(), NS_ALL, nullptr, &hints, &addresses, nullptr, &overlapped, nullptr, &cancel);
	if (lookup == WSA_IO_PENDING) {
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(8);
		while (WaitForSingleObject(overlapped.hEvent, 100) == WAIT_TIMEOUT) {
			if (impl_->stopped.load() || std::chrono::steady_clock::now() >= deadline) {
				GetAddrInfoExCancel(&cancel);
				WaitForSingleObject(overlapped.hEvent, INFINITE);
				break;
			}
		}
		lookup = GetAddrInfoExOverlappedResult(&overlapped);
	}
	CloseHandle(overlapped.hEvent);
	if (lookup != 0 || impl_->stopped.load()) {
		if (addresses) FreeAddrInfoExW(addresses);
		error = L"Could not resolve the remote computer (" + std::to_wstring(lookup) + L")."; return false;
	}
	for (ADDRINFOEXW* address = addresses; address && !impl_->stopped.load(); address = address->ai_next) {
		SOCKET socketHandle = socket(address->ai_family, address->ai_socktype, address->ai_protocol);
		if (socketHandle == INVALID_SOCKET) continue;
		u_long nonblocking = 1;
		if (ioctlsocket(socketHandle, FIONBIO, &nonblocking) != 0) { closesocket(socketHandle); continue; }
		{
			std::lock_guard<std::mutex> lock(impl_->mutex);
			if (impl_->stopped.load()) { closesocket(socketHandle); break; }
			impl_->socket = socketHandle;
		}
		int connected = connect(socketHandle, address->ai_addr, static_cast<int>(address->ai_addrlen));
		if (connected != 0 && WSAGetLastError() == WSAEWOULDBLOCK) {
			const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
			while (!impl_->stopped.load() && std::chrono::steady_clock::now() < deadline) {
				fd_set writeSet, errorSet; FD_ZERO(&writeSet); FD_ZERO(&errorSet);
				FD_SET(socketHandle, &writeSet); FD_SET(socketHandle, &errorSet);
				timeval wait{ 0, 100000 };
				const int ready = select(0, nullptr, &writeSet, &errorSet, &wait);
				if (ready > 0) { connected = FD_ISSET(socketHandle, &writeSet) ? 0 : SOCKET_ERROR; break; }
				if (ready < 0) break;
			}
		}
		if (connected == 0 && !impl_->stopped.load()) {
			nonblocking = 0;
			if (ioctlsocket(socketHandle, FIONBIO, &nonblocking) == 0 && SetSocketTimeouts(socketHandle))
				break;
		}
		std::lock_guard<std::mutex> lock(impl_->mutex);
		closesocket(socketHandle); impl_->socket = INVALID_SOCKET;
	}
	FreeAddrInfoExW(addresses);
	if (impl_->socket == INVALID_SOCKET || impl_->stopped.load()) {
		error = L"Could not connect to the remote computer."; impl_->Cleanup(); return false;
	}
	impl_->context = SSL_CTX_new(TLS_client_method());
	if (!ConfigureTls(impl_->context)) { error = L"Could not initialize TLS."; impl_->Cleanup(); return false; }
	SSL_CTX_set_verify(impl_->context, SSL_VERIFY_NONE, nullptr);
	impl_->ssl = SSL_new(impl_->context);
	if (!impl_->ssl || SSL_set_fd(impl_->ssl, static_cast<int>(impl_->socket)) != 1 || SSL_connect(impl_->ssl) != 1) {
		error = L"TLS connection failed."; impl_->Cleanup(); return false;
	}
	X509* certificate = SSL_get1_peer_certificate(impl_->ssl);
	actualFingerprint = Fingerprint(certificate);
	if (certificate) X509_free(certificate);
	if (actualFingerprint.empty() || expectedFingerprint.empty() || actualFingerprint != expectedFingerprint) {
		error = expectedFingerprint.empty() ? L"Server security code requires confirmation." : L"Server security code does not match the saved code.";
		impl_->Cleanup(); return false;
	}
	unsigned int header[] = { htonl(ProtocolMagic), htonl(static_cast<unsigned int>(password.size() * sizeof(wchar_t))) };
	unsigned char result = 0;
	if (!WriteExact(impl_->ssl, header, sizeof(header)) ||
		!WriteExact(impl_->ssl, password.data(), password.size() * sizeof(wchar_t)) ||
		!ReadExact(impl_->ssl, &result, sizeof(result)) || result != 1) {
		error = L"Authentication failed or the connection was interrupted."; impl_->Cleanup(); return false;
	}
	unsigned int length = 0;
	if (!ReadExact(impl_->ssl, &length, sizeof(length))) {
		error = L"Could not read the remote computer name."; impl_->Cleanup(); return false;
	}
	length = ntohl(length);
	if (length == 0 || length > MAX_COMPUTERNAME_LENGTH * sizeof(wchar_t) || length % sizeof(wchar_t) != 0) {
		error = L"Invalid remote computer name."; impl_->Cleanup(); return false;
	}
	computerName.resize(length / sizeof(wchar_t));
	if (!ReadExact(impl_->ssl, computerName.data(), length) ||
		std::any_of(computerName.begin(), computerName.end(), [](wchar_t c) { return c < 32; })) {
		error = L"Invalid remote computer name."; impl_->Cleanup(); return false;
	}
	return true;
}

bool Client::Read(Metrics& metrics, std::wstring& error)
{
	unsigned int wire[4]{};
	if (!impl_->ssl || !ReadExact(impl_->ssl, wire, sizeof(wire))) {
		error = impl_->stopped.load() ? L"" : L"The remote connection was lost."; return false;
	}
	float values[4]{};
	for (int i = 0; i < 4; ++i) {
		wire[i] = ntohl(wire[i]); std::memcpy(&values[i], &wire[i], sizeof(float));
		if (!std::isfinite(values[i]) || values[i] < 0 || values[i] > 100) {
			error = L"The remote computer sent invalid monitoring data."; return false;
		}
	}
	metrics = { values[0], values[1], values[2], values[3] };
	return true;
}

void Client::Stop()
{
	impl_->stopped.store(true);
	std::lock_guard<std::mutex> lock(impl_->mutex);
	if (impl_->socket != INVALID_SOCKET) shutdown(impl_->socket, SD_BOTH);
}

bool ProtectPassword(const std::wstring& password, std::wstring& protectedText, std::wstring& error)
{
	error.clear();
	if (password.size() > MaxPasswordBytes / sizeof(wchar_t)) {
		error = L"Password is too long.";
		return false;
	}
	DATA_BLOB input{};
	input.cbData = static_cast<DWORD>(password.size() * sizeof(wchar_t));
	input.pbData = reinterpret_cast<BYTE*>(const_cast<wchar_t*>(password.data()));
	LocalBlob encrypted;
	if (!CryptProtectData(&input, L"MiniMonitor password", nullptr, nullptr, nullptr,
		CRYPTPROTECT_UI_FORBIDDEN, &encrypted.blob)) {
		error = WindowsError(L"CryptProtectData");
		return false;
	}
	DWORD count = 0;
	constexpr DWORD flags = CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF;
	if (!CryptBinaryToStringW(encrypted.blob.pbData, encrypted.blob.cbData, flags, nullptr, &count)) {
		error = WindowsError(L"CryptBinaryToStringW");
		return false;
	}
	std::wstring encoded(count, L'\0');
	if (!CryptBinaryToStringW(encrypted.blob.pbData, encrypted.blob.cbData, flags, encoded.data(), &count)) {
		error = WindowsError(L"CryptBinaryToStringW");
		return false;
	}
	encoded.resize(count);
	protectedText = std::move(encoded);
	return true;
}

bool UnprotectPassword(const std::wstring& protectedText, std::wstring& password, std::wstring& error)
{
	error.clear();
	if (protectedText.empty() || protectedText.size() > MaxProtectedCharacters) {
		error = L"Invalid protected password length.";
		return false;
	}
	DWORD count = 0;
	constexpr DWORD flags = CRYPT_STRING_BASE64 | CRYPT_STRING_STRICT;
	if (!CryptStringToBinaryW(protectedText.data(), static_cast<DWORD>(protectedText.size()),
		flags, nullptr, &count, nullptr, nullptr)) {
		error = WindowsError(L"CryptStringToBinaryW");
		return false;
	}
	if (count == 0 || count > MaxProtectedCharacters) {
		error = L"Invalid protected password data.";
		return false;
	}
	std::string encrypted(count, '\0');
	if (!CryptStringToBinaryW(protectedText.data(), static_cast<DWORD>(protectedText.size()),
		flags, reinterpret_cast<BYTE*>(encrypted.data()), &count, nullptr, nullptr)) {
		error = WindowsError(L"CryptStringToBinaryW");
		return false;
	}
	DATA_BLOB input{ count, reinterpret_cast<BYTE*>(encrypted.data()) };
	LocalBlob decrypted;
	decrypted.sensitive = true;
	if (!CryptUnprotectData(&input, nullptr, nullptr, nullptr, nullptr,
		CRYPTPROTECT_UI_FORBIDDEN, &decrypted.blob)) {
		error = WindowsError(L"CryptUnprotectData");
		return false;
	}
	if (decrypted.blob.cbData > MaxPasswordBytes || decrypted.blob.cbData % sizeof(wchar_t) != 0) {
		error = L"Invalid decrypted password data.";
		return false;
	}
	if (decrypted.blob.cbData == 0) password.clear();
	else password.assign(reinterpret_cast<const wchar_t*>(decrypted.blob.pbData),
		decrypted.blob.cbData / sizeof(wchar_t));
	return true;
}
}
