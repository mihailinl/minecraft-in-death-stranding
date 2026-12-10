// A minimal WebSocket client (RFC 6455 text frames) for the link to the Minecraft mod on 127.0.0.1.
// A background thread connects (and reconnects), answers pings and queues received text messages;
// send() may be called from any thread. Nothing waits without a bound: the handshake (kHandshakeMs), a frame once
// begun (kFrameMs), a send to a peer that stopped reading (kSendMs); stop() ends the thread within ~0.1 s whatever the
// peer does (the thread waits for data in short slices and checks it is stopped). Nor does a message grow past the
// cap start() was given (its frames together: over it, the connection is dropped), and a half message never outlives
// its connection; at most 1024 whole messages wait to be polled.
#pragma once
#include <atomic>
#include <deque>
#include <mutex>
#include <string>
#include <thread>

class WsClient
{
public:
	static constexpr int kHandshakeMs = 3000, kFrameMs = 5000, kSendMs = 1000;
	/// The largest message taken unless start() says otherwise: what a single frame was capped at before.
	static constexpr size_t kMaxMessage = size_t(64) << 20;

	void start(const char *host, int port);
	/// A WebSocket at `path` ("/link"), offering `protocol` (a subprotocol: "astra-link.1"; nullptr or "" offers none).
	/// The handshake sends Host as host:port and no Origin; when a protocol was offered, a peer that does not answer
	/// with exactly it is not connected to. A message larger than `maxMessage` bytes drops the connection.
	void start(const char *host, int port, const char *path, const char *protocol, size_t maxMessage = kMaxMessage);
	void stop();
	bool connected() const { return m_connected; }
	/// Bumped on every successful (re)connect, so the caller can resend its state.
	int generation() const { return m_generation; }
	bool send(const std::string &text);
	bool poll(std::string &message);

private:
	void run();
	bool open();
	void close();
	/// Closes `s` if it is still the client's socket (stop() may have closed it already: never twice).
	void drop(uintptr_t s);
	/// Waits until `s` has something to read (data, or the peer closing): false after `ms` (< 0: no limit) or once
	/// the client is stopped.
	bool readable(uintptr_t s, int ms);
	bool sendFrame(int opcode, const char *data, size_t size);
	bool recvAll(uintptr_t s, void *buffer, size_t size);

	std::string m_host;
	std::string m_path = "/", m_protocol;
	size_t m_maxMessage = kMaxMessage;
	int m_port = 0;
	uintptr_t m_socket = ~uintptr_t(0);
	std::atomic<bool> m_connected{false};
	std::atomic<bool> m_stop{false};
	std::atomic<int> m_generation{0};
	std::mutex m_sendLock;
	std::mutex m_queueLock;
	std::deque<std::string> m_queue;
	std::thread m_thread;
	uint32_t m_maskState = 0x9E3779B9u;
};
