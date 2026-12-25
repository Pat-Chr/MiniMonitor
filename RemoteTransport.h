#pragma once

#include <memory>
#include <string>

namespace Remote {
struct Metrics { float cpu = 0, gpu = 0, ram = 0, vram = 0; };

class Server {
public:
	Server();
	~Server();
	bool Start(unsigned short port, const std::wstring& password, std::wstring& fingerprint, std::wstring& error);
	void Stop();
	void Update(const Metrics& metrics);
	std::wstring TakeError();
private:
	struct Impl;
	std::unique_ptr<Impl> impl_;
};

class Client {
public:
	Client();
	~Client();
	bool Connect(const std::wstring& host, unsigned short port, const std::wstring& password, const std::wstring& expectedFingerprint, std::wstring& actualFingerprint, std::wstring& computerName, std::wstring& error);
	bool Read(Metrics& metrics, std::wstring& error);
	void Stop();
private:
	struct Impl;
	std::unique_ptr<Impl> impl_;
};

bool ProtectPassword(const std::wstring& password, std::wstring& protectedText, std::wstring& error);
bool UnprotectPassword(const std::wstring& protectedText, std::wstring& password, std::wstring& error);
}
