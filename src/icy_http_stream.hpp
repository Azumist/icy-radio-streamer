#pragma once

#include "godot_cpp/classes/global_constants.hpp"
#include "godot_cpp/classes/http_client.hpp"
#include "godot_cpp/classes/ref_counted.hpp"
#include "godot_cpp/classes/thread.hpp"
#include "godot_cpp/classes/tls_options.hpp"
#include "godot_cpp/core/binder_common.hpp"
#include "godot_cpp/core/defs.hpp"
#include "godot_cpp/templates/safe_refcount.hpp"
#include "godot_cpp/variant/dictionary.hpp"
#include "godot_cpp/variant/packed_byte_array.hpp"
#include "godot_cpp/variant/packed_string_array.hpp"
#include "godot_cpp/variant/string.hpp"
#include "icy_audio_decoder.hpp"
#include "icy_metadata_demuxer.hpp"
#include <cstdint>

namespace godot {

class IcyHttpStream : public RefCounted {
	GDCLASS(IcyHttpStream, RefCounted);

public:
	enum Result {
		RESULT_STREAM_FINISHED,
		RESULT_CANT_CONNECT,
		RESULT_CANT_RESOLVE,
		RESULT_CONNECTION_ERROR,
		RESULT_TIMEOUT,
		RESULT_REQUEST_FAILED,
		RESULT_REDIRECT_LIMIT_REACHED,
		RESULT_DISCONNECTED,
		RESULT_CANCELLED,
		RESULT_REDIRECT_FAILED,
		RESULT_UNSUPPORTED_FORMAT
	};

private:
	static constexpr int POLL_INTERVAL_USEC = 10000;
	static constexpr int READ_CHUNK_SIZE = 16384;
	static constexpr int MAX_REDIRECTIONS = 8;
	static constexpr int DEFAULT_HTTP_PORT = 80;
	static constexpr int DEFAULT_HTTPS_PORT = 443;
	static constexpr double MSEC_PER_SEC = 1000.0;
	static constexpr real_t DEFAULT_CONNECT_TIMEOUT = 5.0;
	static constexpr real_t DEFAULT_STALL_TIMEOUT = 10.0;

	enum class PollStep {
		KEEP_POLLING,
		// a full chunk was read, so more is likely waiting in the socket; skip the poll interval
		POLL_IMMEDIATELY,
		STOP
	};

	enum class ConnectionPhase {
		CONNECTING,
		AWAITING_RESPONSE,
		STREAMING
	};

	struct ParsedUrl {
		String host;
		String request_string;
		int port = 0;
		bool use_tls = false;
		Error error = OK;
	};

	// the worker shares only these atomics and the decoder's ring with the main thread; everything else it
	// posts through call_deferred, tagged with the generation so events from an older connection are dropped

	Ref<TLSOptions> tls_options;
	Ref<Thread> thread;

	SafeNumeric<int> downloaded;
	SafeFlag thread_request_quit;

	// only changed while no worker is running
	uint32_t generation = 0;

	// main thread only
	real_t stall_timeout = DEFAULT_STALL_TIMEOUT;
	bool requesting = false;
	Ref<IcyAudioDecoder> user_decoder;
	Ref<IcyAudioDecoder> audio_decoder;
	PackedStringArray response_headers;
	String content_type;
	int response_code = 0;

	// worker thread only; the main thread touches these only while the worker is stopped
	Ref<HTTPClient> client;
	Ref<IcyAudioDecoder> worker_decoder;
	bool is_decoder_user_supplied = false;
	ConnectionPhase phase = ConnectionPhase::CONNECTING;
	String request_string;
	String url;
	PackedStringArray request_headers;
	IcyMetadataDemuxer icy_demuxer;

	// the connect timeout applies until the response headers are in (redirects included), then the stall timeout
	// takes over and is restarted by every body chunk; 0 disables the one it is copied into
	uint64_t timeout_msec = 0;
	uint64_t timeout_start_msec = 0;
	uint64_t stall_timeout_msec = 0;

	int redirections = 0;
	int port = 0;
	bool use_tls = false;
	bool parse_icy_metadata = false;

	// worker thread
	void _thread_func();
	PollStep _update_connection();
	void _process_chunk(const PackedByteArray &p_chunk);
	void _forward_data_to_decoder(const uint8_t *p_data, int p_size);
	void _post_response(int p_code, const PackedStringArray &p_headers, const String &p_content_type);
	void _post_connected();
	void _post_metadata(const uint8_t *p_data, int p_size);
	void _finish_with_result(int p_status);

	Error _connect_socket();
	PollStep _handle_response();
	PollStep _attach_decoder(const String &p_content_type, int p_bitrate_kbps);
	PollStep _follow_redirect(const PackedStringArray &p_headers);

	static ParsedUrl _parse_url(const String &p_url);
	void _apply_parsed_url(const ParsedUrl &p_parsed);

	// main thread, from the message queue
	void _on_worker_response(uint32_t p_generation, int p_code, const PackedStringArray &p_headers, const String &p_content_type);
	void _on_worker_connected(uint32_t p_generation, const Ref<IcyAudioDecoder> &p_decoder);
	void _on_worker_metadata(uint32_t p_generation, const String &p_metadata);
	void _on_worker_finished(uint32_t p_generation, int p_status);
	void _stop_worker();

protected:
	static void _bind_methods();

public:
	IcyHttpStream();
	~IcyHttpStream();

	// the public API is main thread only
	Error request(const String &p_url, real_t p_connect_timeout = DEFAULT_CONNECT_TIMEOUT, bool p_parse_metadata = false, const PackedStringArray &p_custom_headers = PackedStringArray());
	void cancel_request();
	// true until connection_closed has been emitted for the current request
	bool is_requesting() const;
	// read by request(); takes effect on the next request
	void set_stall_timeout(real_t p_seconds);
	real_t get_stall_timeout() const;
	String get_content_mime_type() const;
	int get_response_code() const;
	// optional: a decoder supplied here (before request()) is used as is, for every connection, and the stream
	// does not apply icy-br to it. Pass null to go back to letting the stream create one per connection
	void set_audio_decoder(const Ref<IcyAudioDecoder> p_decoder);
	// the decoder receiving this connection's data; created by the time connection_opened is emitted
	Ref<IcyAudioDecoder> get_audio_decoder() const;
	PackedStringArray get_response_headers() const;
	Dictionary get_response_headers_as_dictionary() const;
	int get_downloaded_bytes() const;
};

} //namespace godot

VARIANT_ENUM_CAST(IcyHttpStream::Result);
