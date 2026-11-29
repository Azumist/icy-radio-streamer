#include "icy_http_stream.hpp"
#include "godot_cpp/classes/global_constants.hpp"
#include "godot_cpp/classes/http_client.hpp"
#include "godot_cpp/classes/os.hpp"
#include "godot_cpp/classes/time.hpp"
#include "godot_cpp/classes/tls_options.hpp"
#include "godot_cpp/core/class_db.hpp"
#include "godot_cpp/core/error_macros.hpp"
#include "godot_cpp/variant/callable_method_pointer.hpp"
#include "godot_cpp/variant/packed_byte_array.hpp"
#include "godot_cpp/variant/packed_string_array.hpp"
#include <cstdint>

using namespace godot;

IcyHttpStream::IcyHttpStream() {
	client.instantiate();
	client->set_read_chunk_size(READ_CHUNK_SIZE);
	tls_options = TLSOptions::client();
	thread.instantiate();
}

IcyHttpStream::~IcyHttpStream() {
	_stop_worker();
	client->close();
}

// HTTPClient never blocks, so the worker sees the flag within one poll interval
void IcyHttpStream::_stop_worker() {
	thread_request_quit.set();
	if (thread.is_valid() && thread->is_started()) {
		thread->wait_to_finish();
	}
}

void IcyHttpStream::_bind_methods() {
	ClassDB::bind_method(D_METHOD("request", "url", "connect_timeout", "parse_metadata", "custom_headers"), &IcyHttpStream::request, DEFVAL(DEFAULT_CONNECT_TIMEOUT), DEFVAL(false), DEFVAL(PackedStringArray()));
	ClassDB::bind_method(D_METHOD("cancel_request"), &IcyHttpStream::cancel_request);
	ClassDB::bind_method(D_METHOD("is_requesting"), &IcyHttpStream::is_requesting);
	ClassDB::bind_method(D_METHOD("set_stall_timeout", "seconds"), &IcyHttpStream::set_stall_timeout);
	ClassDB::bind_method(D_METHOD("get_stall_timeout"), &IcyHttpStream::get_stall_timeout);
	ClassDB::bind_method(D_METHOD("get_content_mime_type"), &IcyHttpStream::get_content_mime_type);
	ClassDB::bind_method(D_METHOD("get_response_code"), &IcyHttpStream::get_response_code);
	ClassDB::bind_method(D_METHOD("get_response_headers"), &IcyHttpStream::get_response_headers);
	ClassDB::bind_method(D_METHOD("get_response_headers_as_dictionary"), &IcyHttpStream::get_response_headers_as_dictionary);
	ClassDB::bind_method(D_METHOD("get_downloaded_bytes"), &IcyHttpStream::get_downloaded_bytes);
	ClassDB::bind_method(D_METHOD("set_audio_decoder", "audio_decoder"), &IcyHttpStream::set_audio_decoder);
	ClassDB::bind_method(D_METHOD("get_audio_decoder"), &IcyHttpStream::get_audio_decoder);

	ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "stall_timeout", PROPERTY_HINT_RANGE, "0,60,0.1,or_greater,suffix:s"), "set_stall_timeout", "get_stall_timeout");

	ADD_SIGNAL(MethodInfo("connection_opened"));
	ADD_SIGNAL(MethodInfo("connection_closed", PropertyInfo(Variant::INT, "result")));
	ADD_SIGNAL(MethodInfo("metadata_received", PropertyInfo(Variant::STRING, "metadata")));

	BIND_ENUM_CONSTANT(RESULT_STREAM_FINISHED);
	BIND_ENUM_CONSTANT(RESULT_CANT_CONNECT);
	BIND_ENUM_CONSTANT(RESULT_CANT_RESOLVE);
	BIND_ENUM_CONSTANT(RESULT_CONNECTION_ERROR);
	BIND_ENUM_CONSTANT(RESULT_TIMEOUT);
	BIND_ENUM_CONSTANT(RESULT_REQUEST_FAILED);
	BIND_ENUM_CONSTANT(RESULT_REDIRECT_LIMIT_REACHED);
	BIND_ENUM_CONSTANT(RESULT_DISCONNECTED);
	BIND_ENUM_CONSTANT(RESULT_CANCELLED);
	BIND_ENUM_CONSTANT(RESULT_REDIRECT_FAILED);
	BIND_ENUM_CONSTANT(RESULT_UNSUPPORTED_FORMAT);
}

IcyHttpStream::ParsedUrl IcyHttpStream::_parse_url(const String &p_url) {
	ParsedUrl result;

	String scheme;
	String fragment;
	String parsed_url = p_url;

	int frag_idx = parsed_url.find("#");
	if (frag_idx != -1) {
		fragment = parsed_url.substr(frag_idx + 1);
		parsed_url = parsed_url.substr(0, frag_idx);
	}

	int scheme_idx = parsed_url.find("://");
	if (scheme_idx != -1) {
		scheme = parsed_url.substr(0, scheme_idx + 3);
		parsed_url = parsed_url.substr(scheme_idx + 3);
	} else {
		result.error = ERR_INVALID_PARAMETER;
		return result;
	}

	int path_idx = parsed_url.find("/");
	if (path_idx != -1) {
		result.request_string = parsed_url.substr(path_idx);
		parsed_url = parsed_url.substr(0, path_idx);
	} else {
		result.request_string = "/";
	}

	int port_idx = parsed_url.rfind(":");
	if (port_idx != -1) {
		// check for IPv6 brackets to ensure a colon from inside an IPv6 address won't be detected
		int bracket_idx = parsed_url.rfind("]");
		if (bracket_idx == -1 || port_idx > bracket_idx) {
			result.port = parsed_url.substr(port_idx + 1).to_int();
			result.host = parsed_url.substr(0, port_idx);
		} else {
			result.host = parsed_url;
		}
	} else {
		result.host = parsed_url;
	}

	if (scheme == "https://") {
		result.use_tls = true;
	} else if (scheme != "http://") {
		result.error = ERR_INVALID_PARAMETER;
		return result;
	}

	if (result.port == 0) {
		result.port = result.use_tls ? DEFAULT_HTTPS_PORT : DEFAULT_HTTP_PORT;
	}

	return result;
}

void IcyHttpStream::_apply_parsed_url(const ParsedUrl &p_parsed) {
	url = p_parsed.host;
	port = p_parsed.port;
	use_tls = p_parsed.use_tls;
	request_string = p_parsed.request_string;
}

Error IcyHttpStream::_connect_socket() {
	return client->connect_to_host(url, port, use_tls ? tls_options : nullptr);
}

Error IcyHttpStream::request(const String &p_url, real_t p_connect_timeout, bool p_parse_metadata, const PackedStringArray &p_custom_headers) {
	if (requesting) { return ERR_BUSY; }

	ParsedUrl parsed = _parse_url(p_url);
	if (parsed.error != OK) { return parsed.error; }

	// a finished worker may not have returned yet
	if (thread->is_started()) {
		thread->wait_to_finish();
	}

	++generation;

	_apply_parsed_url(parsed);

	phase = ConnectionPhase::CONNECTING;
	redirections = 0;
	downloaded.set(0);
	content_type = "";
	response_code = 0;
	response_headers.clear();

	audio_decoder = user_decoder;
	worker_decoder = user_decoder;
	is_decoder_user_supplied = user_decoder.is_valid();

	parse_icy_metadata = p_parse_metadata;
	timeout_msec = static_cast<uint64_t>(p_connect_timeout * MSEC_PER_SEC);
	stall_timeout_msec = static_cast<uint64_t>(stall_timeout * MSEC_PER_SEC);
	timeout_start_msec = Time::get_singleton()->get_ticks_msec();

	request_headers.clear();
	request_headers.push_back("Connection: close");

	if (p_parse_metadata) {
		request_headers.push_back("Icy-MetaData: 1");
	}
	request_headers.append_array(p_custom_headers);

	icy_demuxer.reset(0);

	requesting = true;
	thread_request_quit.clear();

	Error err = thread->start(callable_mp(this, &IcyHttpStream::_thread_func));
	if (err != OK) {
		requesting = false;
	}
	ERR_FAIL_COND_V_MSG(err != OK, err, "IcyHttpStream: could not start the network thread.");

	return OK;
}

// a result still in the message queue is dropped in favour of RESULT_CANCELLED
void IcyHttpStream::cancel_request() {
	if (!requesting) { return; }

	_stop_worker();
	client->close();

	++generation;
	requesting = false;
	call_deferred("emit_signal", "connection_closed", RESULT_CANCELLED);
}

bool IcyHttpStream::is_requesting() const {
	return requesting;
}

void IcyHttpStream::set_stall_timeout(real_t p_seconds) {
	stall_timeout = MAX(p_seconds, static_cast<real_t>(0));
}

real_t IcyHttpStream::get_stall_timeout() const {
	return stall_timeout;
}

String IcyHttpStream::get_content_mime_type() const {
	return content_type;
}

int IcyHttpStream::get_response_code() const {
	return response_code;
}

void IcyHttpStream::set_audio_decoder(const Ref<IcyAudioDecoder> p_decoder) {
	user_decoder = p_decoder;
	if (!requesting) {
		audio_decoder = p_decoder;
	}
}

Ref<IcyAudioDecoder> IcyHttpStream::get_audio_decoder() const {
	return audio_decoder;
}

PackedStringArray IcyHttpStream::get_response_headers() const {
	return response_headers;
}

int IcyHttpStream::get_downloaded_bytes() const {
	return downloaded.get();
}

Dictionary IcyHttpStream::get_response_headers_as_dictionary() const {
	Dictionary dict;

	for (int i = 0; i < response_headers.size(); ++i) {
		int sp = response_headers[i].find(":");
		if (sp == -1) { continue; }
		String key = response_headers[i].substr(0, sp).strip_edges().to_lower();
		String value = response_headers[i].substr(sp + 1).strip_edges();
		dict[key] = value;
	}

	return dict;
}

void IcyHttpStream::_thread_func() {
	if (_connect_socket() != OK) {
		_finish_with_result(RESULT_CANT_CONNECT);
	} else {
		while (!thread_request_quit.is_set()) {
			if (timeout_msec > 0) {
				uint64_t current_ticks = Time::get_singleton()->get_ticks_msec();
				if (current_ticks - timeout_start_msec > timeout_msec) {
					_finish_with_result(RESULT_TIMEOUT);
					break;
				}
			}

			const PollStep step = _update_connection();
			if (step == PollStep::STOP) { break; }
			if (step == PollStep::KEEP_POLLING) {
				OS::get_singleton()->delay_usec(POLL_INTERVAL_USEC);
			}
		}
	}

	client->close();
}

IcyHttpStream::PollStep IcyHttpStream::_update_connection() {
	PackedByteArray chunk;
	HTTPClient::Status current_status = client->get_status();

	switch(current_status) {
		case HTTPClient::STATUS_DISCONNECTED: {
			_finish_with_result(RESULT_DISCONNECTED);
			return PollStep::STOP;
		}
		case HTTPClient::STATUS_RESOLVING:
		case HTTPClient::STATUS_CONNECTING:
		case HTTPClient::STATUS_REQUESTING: {
			client->poll();
			return PollStep::KEEP_POLLING;
		}
		case HTTPClient::STATUS_CANT_RESOLVE: {
			_finish_with_result(RESULT_CANT_RESOLVE);
			return PollStep::STOP;
		}
		case HTTPClient::STATUS_CANT_CONNECT: {
			_finish_with_result(RESULT_CANT_CONNECT);
			return PollStep::STOP;
		}
		case HTTPClient::STATUS_CONNECTED: {
			if (phase != ConnectionPhase::CONNECTING) {
				// reached end of chunked transfer or standard stream (unlikely for icecast unless it disconnects)
				_finish_with_result(RESULT_STREAM_FINISHED);
				return PollStep::STOP;
			}

			Error err = client->request(HTTPClient::METHOD_GET, request_string, request_headers);
			if (err != OK) {
				_finish_with_result(RESULT_CONNECTION_ERROR);
				return PollStep::STOP;
			}

			phase = ConnectionPhase::AWAITING_RESPONSE;
			return PollStep::KEEP_POLLING;
		}
		case HTTPClient::STATUS_BODY: {
			if (phase == ConnectionPhase::AWAITING_RESPONSE) {
				if (_handle_response() == PollStep::STOP) { return PollStep::STOP; }
			}

			client->poll();
			if (client->get_status() != HTTPClient::STATUS_BODY) {
				return PollStep::KEEP_POLLING;
			}

			chunk = client->read_response_body_chunk();
			break;
		}
		case HTTPClient::STATUS_CONNECTION_ERROR:
		case HTTPClient::STATUS_TLS_HANDSHAKE_ERROR: {
			_finish_with_result(RESULT_CONNECTION_ERROR);
			return PollStep::STOP;
		}
	}

	if (chunk.size() > 0) {
		downloaded.add(chunk.size());
		timeout_start_msec = Time::get_singleton()->get_ticks_msec();
		_process_chunk(chunk);
	}

	return chunk.size() == READ_CHUNK_SIZE ? PollStep::POLL_IMMEDIATELY : PollStep::KEEP_POLLING;
}

IcyHttpStream::PollStep IcyHttpStream::_handle_response() {
	if (!client->has_response()) {
		_finish_with_result(RESULT_REQUEST_FAILED);
		return PollStep::STOP;
	}

	PackedStringArray new_headers = client->get_response_headers();
	int new_response_code = client->get_response_code();
	// SHOUTcast v1 answers "ICY 200 OK" instead of an HTTP status line. HTTPClient only parses a status code from
	// a first line starting with "HTTP"; anything else is kept as an ordinary header and the code stays 0
	if (new_response_code == 0 && new_headers.size() > 0 && new_headers[0].begins_with("ICY ")) {
		new_response_code = new_headers[0].get_slicec(' ', 1).to_int();
	}

	String new_content_type;
	int bitrate_kbps = 0;
	int metaint = 0;

	for (int i = 0; i < new_headers.size(); ++i) {
		const int sep = new_headers[i].find(":");
		if (sep == -1) { continue; }
		const String key = new_headers[i].substr(0, sep).strip_edges().to_lower();
		const String value = new_headers[i].substr(sep + 1).strip_edges();

		if (key == "content-type") {
			new_content_type = value;
		} else if (key == "icy-metaint") {
			metaint = value.to_int();
		} else if (key == "icy-br") {
			bitrate_kbps = value.to_int();
		}
	}

	// posted for redirects and failures too, so connection_closed handlers can read the code
	_post_response(new_response_code, new_headers, new_content_type);

	const bool is_redirect = new_response_code == 301 
		|| new_response_code == 302 
		|| new_response_code == 303
		|| new_response_code == 307 
		|| new_response_code == 308;
		
	if (is_redirect) {
		return _follow_redirect(new_headers);
	}

	if (new_response_code < 200 || new_response_code >= 300) {
		_finish_with_result(RESULT_REQUEST_FAILED);
		return PollStep::STOP;
	}

	if (parse_icy_metadata) {
		icy_demuxer.reset(metaint);
	}

	if (_attach_decoder(new_content_type, bitrate_kbps) == PollStep::STOP) { return PollStep::STOP; }

	// headers are in: from here on the timeout watches for a stalled body instead of a slow connect
	timeout_msec = stall_timeout_msec;
	timeout_start_msec = Time::get_singleton()->get_ticks_msec();
	phase = ConnectionPhase::STREAMING;

	_post_connected();

	return PollStep::KEEP_POLLING;
}

// created on the worker so the first body byte lands in a ring instead of being dropped while connection_opened
// waits in the message queue; the registry is read-only after init
IcyHttpStream::PollStep IcyHttpStream::_attach_decoder(const String &p_content_type, int p_bitrate_kbps) {
	if (is_decoder_user_supplied) { return PollStep::KEEP_POLLING; }

	Ref<IcyAudioDecoder> decoder = IcyAudioDecoder::create_for_mime_type(p_content_type);
	if (decoder.is_null()) {
		ERR_PRINT("IcyHttpStream: no decoder registered for content type '" + p_content_type + "'");
		_finish_with_result(RESULT_UNSUPPORTED_FORMAT);
		return PollStep::STOP;
	}
	if (p_bitrate_kbps > 0) {
		decoder->set_bitrate_hint(p_bitrate_kbps);
	}

	worker_decoder = decoder;
	return PollStep::KEEP_POLLING;
}

IcyHttpStream::PollStep IcyHttpStream::_follow_redirect(const PackedStringArray &p_headers) {
	if (redirections >= MAX_REDIRECTIONS) {
		_finish_with_result(RESULT_REDIRECT_LIMIT_REACHED);
		return PollStep::STOP;
	}

	const String location_prefix = "location: ";
	String new_request;
	for (int i = 0; i < p_headers.size(); ++i) {
		if (p_headers[i].to_lower().begins_with(location_prefix)) {
			new_request = p_headers[i].substr(location_prefix.length()).strip_edges();
		}
	}

	if (new_request.is_empty()) {
		_finish_with_result(RESULT_REDIRECT_FAILED);
		return PollStep::STOP;
	}

	if (new_request.begins_with("http")) {
		ParsedUrl parsed = _parse_url(new_request);
		if (parsed.error != OK) {
			_finish_with_result(RESULT_REDIRECT_FAILED);
			return PollStep::STOP;
		}
		_apply_parsed_url(parsed);
	} else {
		request_string = new_request;
	}

	client->close();
	Error err = _connect_socket();
	if (err != OK) {
		_finish_with_result(RESULT_REDIRECT_FAILED);
		return PollStep::STOP;
	}

	phase = ConnectionPhase::CONNECTING;
	downloaded.set(0);
	++redirections;
	icy_demuxer.reset(0);

	return PollStep::KEEP_POLLING;
}

// the demuxer hands out views into p_chunk; nothing is sliced or copied before reaching the ring
void IcyHttpStream::_process_chunk(const PackedByteArray &p_chunk) {
	icy_demuxer.feed(p_chunk.ptr(), p_chunk.size(),
			[this](const uint8_t *p_data, int p_size) { _forward_data_to_decoder(p_data, p_size); },
			[this](const uint8_t *p_data, int p_size) { _post_metadata(p_data, p_size); });
}

// not deferred on purpose: the decoder is thread-safe and audio data must not wait a frame in the message queue
void IcyHttpStream::_forward_data_to_decoder(const uint8_t *p_data, int p_size) {
	if (worker_decoder.is_valid()) {
		worker_decoder->push_encoded_data(p_data, static_cast<size_t>(p_size));
	}
}

void IcyHttpStream::_post_response(int p_code, const PackedStringArray &p_headers, const String &p_content_type) {
	callable_mp(this, &IcyHttpStream::_on_worker_response).call_deferred(generation, p_code, p_headers, p_content_type);
}

void IcyHttpStream::_post_connected() {
	callable_mp(this, &IcyHttpStream::_on_worker_connected).call_deferred(generation, worker_decoder);
}

// string decoding and cleanup happen here on the worker thread, only the emit is deferred
void IcyHttpStream::_post_metadata(const uint8_t *p_data, int p_size) {
	String meta_str;
	if (meta_str.parse_utf8(reinterpret_cast<const char *>(p_data), p_size) != OK) {
		// some SHOUTcast v1 servers send Latin-1; every byte maps to the code point of the same value
		meta_str = String();
		for (int i = 0; i < p_size; ++i) {
			meta_str += String::chr(p_data[i]);
		}
	}
	// icecast pads metadata with null bytes, strip before emitting
	String clean_meta = meta_str.strip_edges().replace(String::chr(0), "");
	if (!clean_meta.is_empty()) {
		callable_mp(this, &IcyHttpStream::_on_worker_metadata).call_deferred(generation, clean_meta);
	}
}

void IcyHttpStream::_finish_with_result(int p_status) {
	thread_request_quit.set();
	callable_mp(this, &IcyHttpStream::_on_worker_finished).call_deferred(generation, p_status);
}

void IcyHttpStream::_on_worker_response(uint32_t p_generation, int p_code, const PackedStringArray &p_headers, const String &p_content_type) {
	if (p_generation != generation) { return; }
	response_code = p_code;
	response_headers = p_headers;
	content_type = p_content_type;
}

void IcyHttpStream::_on_worker_connected(uint32_t p_generation, const Ref<IcyAudioDecoder> &p_decoder) {
	if (p_generation != generation) { return; }
	audio_decoder = p_decoder;
	emit_signal("connection_opened");
}

void IcyHttpStream::_on_worker_metadata(uint32_t p_generation, const String &p_metadata) {
	if (p_generation != generation) { return; }
	emit_signal("metadata_received", p_metadata);
}

// cleared before emitting so a handler can call request() again
void IcyHttpStream::_on_worker_finished(uint32_t p_generation, int p_status) {
	if (p_generation != generation) { return; }
	requesting = false;
	emit_signal("connection_closed", p_status);
}
