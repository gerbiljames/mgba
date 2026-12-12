/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */
#include <mgba/feature/bhc-server.h>

#include <mgba/core/core.h>
#include <mgba/core/log.h>
#include <mgba-util/socket.h>
#include <mgba-util/threading.h>

#include <json.h>
#include <sys/time.h>

#define BHC_PORT_FIRST 43055
#define BHC_PORT_COUNT 5
#define BHC_SCRIPT_VERSION "1"
#define BHC_POLL_MS 100
#define BHC_WAIT_SLICE_MS 50
#define BHC_TIMEOUT_MS 5000
#define BHC_RECV_CHUNK 4096

mLOG_DECLARE_CATEGORY(BHC);
mLOG_DEFINE_CATEGORY(BHC, "BizHawk Client", "bhc");

enum BHCRequestType {
	BHC_UNKNOWN,
	BHC_PING,
	BHC_SYSTEM,
	BHC_PREFERRED_CORES,
	BHC_HASH,
	BHC_MEMORY_SIZE,
	BHC_GUARD,
	BHC_LOCK,
	BHC_UNLOCK,
	BHC_READ,
	BHC_WRITE,
	BHC_DISPLAY_MESSAGE,
	BHC_SET_MESSAGE_INTERVAL,
};

static const struct {
	const char* request;
	const char* response;
} _bhcTypes[] = {
	[BHC_UNKNOWN] = { NULL, "ERROR" },
	[BHC_PING] = { "PING", "PONG" },
	[BHC_SYSTEM] = { "SYSTEM", "SYSTEM_RESPONSE" },
	[BHC_PREFERRED_CORES] = { "PREFERRED_CORES", "PREFERRED_CORES_RESPONSE" },
	[BHC_HASH] = { "HASH", "HASH_RESPONSE" },
	[BHC_MEMORY_SIZE] = { "MEMORY_SIZE", "MEMORY_SIZE_RESPONSE" },
	[BHC_GUARD] = { "GUARD", "GUARD_RESPONSE" },
	[BHC_LOCK] = { "LOCK", "LOCKED" },
	[BHC_UNLOCK] = { "UNLOCK", "UNLOCKED" },
	[BHC_READ] = { "READ", "READ_RESPONSE" },
	[BHC_WRITE] = { "WRITE", "WRITE_RESPONSE" },
	[BHC_DISPLAY_MESSAGE] = { "DISPLAY_MESSAGE", "DISPLAY_MESSAGE_RESPONSE" },
	[BHC_SET_MESSAGE_INTERVAL] = { "SET_MESSAGE_INTERVAL", "SET_MESSAGE_INTERVAL_RESPONSE" },
};

struct BHCDomainName {
	const char* name;
	const char* internalName;
};

static const struct BHCDomainName _gbDomains[] = {
	{ "ROM", "cart0" },
	{ "VRAM", "vram" },
	{ "SRAM", "sram" },
	{ "CartRAM", "sram" },
	{ "WRAM", "wram" },
	{ "OAM", "oam" },
	{ "IO", "io" },
	{ "HRAM", "hram" },
	{ NULL, NULL }
};

static const struct BHCDomainName _gbaDomains[] = {
	{ "BIOS", "bios" },
	{ "ROM", "cart0" },
	{ "EWRAM", "wram" },
	{ "IWRAM", "iwram" },
	{ "VRAM", "vram" },
	{ "OAM", "oam" },
	{ "Combined WRAM", "wram" },
	{ "SRAM", "sram" },
	{ "CartRAM", "sram" },
	{ NULL, NULL }
};

struct BHCDomain {
	bool bus;
	uint32_t busSize;
	const struct mCoreMemoryBlock* block;
};

struct BHCRequest {
	enum BHCRequestType type;
	char domain[32];
	uint32_t address;
	uint32_t size;
	uint8_t* data;
	size_t dataSize;
	char* text;

	bool skipped;
	const char* error;
	char errorBuffer[64];
	bool guardPassed;
	uint8_t* result;
	uint64_t value;
	const char* system;
};

struct mBHCServer {
	struct mCore* core;
	struct mCoreCallbacks callbacks;
	Thread thread;
	Mutex mutex;
	Condition batchReady;
	Condition batchDone;

	bool stop;
	bool connected;
	bool locked;
	bool batchPending;
	struct BHCRequest* batch;
	size_t batchSize;

	Socket listener;
	Socket client;
	char* in;
	size_t inLength;
	size_t inCapacity;
	char* out;
	size_t outLength;
	size_t outCapacity;
};

// ConditionWaitTimed is unreliable for long waits on some platforms, so deadlines are tracked here
static int64_t _nowMs(void) {
	struct timeval tv;
	gettimeofday(&tv, NULL);
	return (int64_t) tv.tv_sec * 1000 + tv.tv_usec / 1000;
}

static const char _b64Chars[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

static int _b64Value(char c) {
	if (c >= 'A' && c <= 'Z') {
		return c - 'A';
	}
	if (c >= 'a' && c <= 'z') {
		return c - 'a' + 26;
	}
	if (c >= '0' && c <= '9') {
		return c - '0' + 52;
	}
	if (c == '+') {
		return 62;
	}
	if (c == '/') {
		return 63;
	}
	return -1;
}

static uint8_t* _b64Decode(const char* in, size_t* outSize) {
	size_t length = strlen(in);
	uint8_t* out = malloc(length / 4 * 3 + 3);
	size_t o = 0;
	uint32_t bits = 0;
	int nBits = 0;
	size_t i;
	for (i = 0; i < length; ++i) {
		if (in[i] == '=') {
			break;
		}
		int value = _b64Value(in[i]);
		if (value < 0) {
			free(out);
			return NULL;
		}
		bits = (bits << 6) | value;
		nBits += 6;
		if (nBits >= 8) {
			nBits -= 8;
			out[o++] = bits >> nBits;
			bits &= (1 << nBits) - 1;
		}
	}
	*outSize = o;
	return out;
}

static void _outReserve(struct mBHCServer* server, size_t extra) {
	if (server->outLength + extra <= server->outCapacity) {
		return;
	}
	size_t capacity = server->outCapacity ? server->outCapacity : 1024;
	while (capacity < server->outLength + extra) {
		capacity *= 2;
	}
	server->out = realloc(server->out, capacity);
	server->outCapacity = capacity;
}

static void _outAppend(struct mBHCServer* server, const char* text) {
	size_t length = strlen(text);
	_outReserve(server, length);
	memcpy(&server->out[server->outLength], text, length);
	server->outLength += length;
}

static void _outPrintf(struct mBHCServer* server, const char* format, ...) {
	char buffer[128];
	va_list args;
	va_start(args, format);
	vsnprintf(buffer, sizeof(buffer), format, args);
	va_end(args);
	_outAppend(server, buffer);
}

static void _outString(struct mBHCServer* server, const char* text) {
	_outReserve(server, strlen(text) * 6 + 2);
	server->out[server->outLength++] = '"';
	for (; *text; ++text) {
		unsigned char c = *text;
		if (c == '"' || c == '\\') {
			server->out[server->outLength++] = '\\';
			server->out[server->outLength++] = c;
		} else if (c < 0x20) {
			server->outLength += sprintf(&server->out[server->outLength], "\\u%04x", c);
		} else {
			server->out[server->outLength++] = c;
		}
	}
	server->out[server->outLength++] = '"';
}

static void _outBase64(struct mBHCServer* server, const uint8_t* data, size_t size) {
	_outReserve(server, (size + 2) / 3 * 4 + 2);
	char* out = &server->out[server->outLength];
	*out++ = '"';
	size_t i;
	for (i = 0; i + 2 < size; i += 3) {
		uint32_t bits = (data[i] << 16) | (data[i + 1] << 8) | data[i + 2];
		*out++ = _b64Chars[(bits >> 18) & 0x3F];
		*out++ = _b64Chars[(bits >> 12) & 0x3F];
		*out++ = _b64Chars[(bits >> 6) & 0x3F];
		*out++ = _b64Chars[bits & 0x3F];
	}
	if (i < size) {
		uint32_t bits = data[i] << 16;
		if (i + 1 < size) {
			bits |= data[i + 1] << 8;
		}
		*out++ = _b64Chars[(bits >> 18) & 0x3F];
		*out++ = _b64Chars[(bits >> 12) & 0x3F];
		*out++ = i + 1 < size ? _b64Chars[(bits >> 6) & 0x3F] : '=';
		*out++ = '=';
	}
	*out++ = '"';
	server->outLength = out - server->out;
}

static void _freeBatch(struct BHCRequest* batch, size_t size) {
	size_t i;
	for (i = 0; i < size; ++i) {
		free(batch[i].data);
		free(batch[i].text);
		free(batch[i].result);
	}
	free(batch);
}

static const char* _getString(struct json_object* obj, const char* key) {
	struct json_object* field;
	if (!json_object_object_get_ex(obj, key, &field)) {
		return NULL;
	}
	return json_object_get_string(field);
}

static void _parseRequest(struct BHCRequest* request, struct json_object* obj) {
	if (!json_object_is_type(obj, json_type_object)) {
		request->error = "Request is not an object";
		return;
	}
	struct json_object* field;
	const char* type = _getString(obj, "type");
	if (!type) {
		type = "";
	}
	size_t i;
	for (i = 1; i < sizeof(_bhcTypes) / sizeof(*_bhcTypes); ++i) {
		if (strcmp(type, _bhcTypes[i].request) == 0) {
			request->type = i;
			break;
		}
	}
	if (request->type == BHC_UNKNOWN) {
		snprintf(request->errorBuffer, sizeof(request->errorBuffer), "Unknown command: %s", type);
		request->error = request->errorBuffer;
		return;
	}
	const char* domain = _getString(obj, "domain");
	if (domain) {
		strncpy(request->domain, domain, sizeof(request->domain) - 1);
	}
	if (json_object_object_get_ex(obj, "address", &field)) {
		request->address = json_object_get_int64(field);
	}
	if (json_object_object_get_ex(obj, "size", &field)) {
		request->size = json_object_get_int64(field);
	}
	const char* message = _getString(obj, "message");
	if (message) {
		request->text = strdup(message);
	}
	const char* dataField = NULL;
	if (request->type == BHC_GUARD) {
		dataField = "expected_data";
	} else if (request->type == BHC_WRITE) {
		dataField = "value";
	}
	const char* data = dataField ? _getString(obj, dataField) : NULL;
	if (data) {
		request->data = _b64Decode(data, &request->dataSize);
		if (!request->data) {
			request->error = "Invalid base64 data";
		}
	}
}

static bool _findDomain(struct mCore* core, const char* name, struct BHCDomain* domain) {
	enum mPlatform platform = core->platform(core);
	if (strcmp(name, "System Bus") == 0) {
		domain->bus = true;
		domain->busSize = platform == mPLATFORM_GBA ? 0x10000000 : 0x10000;
		domain->block = NULL;
		return true;
	}
	const struct BHCDomainName* names = platform == mPLATFORM_GBA ? _gbaDomains : _gbDomains;
	const char* internalName = NULL;
	for (; names->name; ++names) {
		if (strcmp(name, names->name) == 0) {
			internalName = names->internalName;
			break;
		}
	}
	if (!internalName) {
		return false;
	}
	const struct mCoreMemoryBlock* blocks;
	size_t nBlocks = core->listMemoryBlocks(core, &blocks);
	size_t i;
	for (i = 0; i < nBlocks; ++i) {
		if (blocks[i].flags != mCORE_MEMORY_VIRTUAL && strcmp(blocks[i].internalName, internalName) == 0) {
			domain->bus = false;
			domain->block = &blocks[i];
			return true;
		}
	}
	return false;
}

static uint32_t _segmentAddress(const struct mCoreMemoryBlock* block, uint32_t address, int* segment) {
	uint32_t segmentSize = block->end - block->start;
	uint32_t segmentStart = block->segmentStart - block->start;
	if (block->segmentStart) {
		segmentSize -= segmentStart;
	}
	uint32_t segmentAddress = address % segmentSize;
	*segment = address / segmentSize;
	segmentAddress += block->start;
	if (block->segmentStart && *segment) {
		segmentAddress += segmentStart;
	}
	return segmentAddress;
}

static uint8_t _domainRead8(struct mCore* core, const struct BHCDomain* domain, uint32_t address) {
	if (domain->bus) {
		return core->busRead8(core, address);
	}
	int segment;
	uint32_t segmentAddress = _segmentAddress(domain->block, address, &segment);
	return core->rawRead8(core, segmentAddress, segment);
}

static void _domainWrite8(struct mCore* core, const struct BHCDomain* domain, uint32_t address, uint8_t value) {
	if (domain->bus) {
		core->busWrite8(core, address, value);
		return;
	}
	int segment;
	uint32_t segmentAddress = _segmentAddress(domain->block, address, &segment);
	core->rawWrite8(core, segmentAddress, segment, value);
}

static void _runRequest(struct mBHCServer* server, struct BHCRequest* request) {
	struct mCore* core = server->core;
	struct BHCDomain domain;
	switch (request->type) {
	case BHC_MEMORY_SIZE:
	case BHC_GUARD:
	case BHC_READ:
	case BHC_WRITE:
		if (!_findDomain(core, request->domain, &domain)) {
			snprintf(request->errorBuffer, sizeof(request->errorBuffer), "Unknown memory domain: %s", request->domain);
			request->error = request->errorBuffer;
			return;
		}
		break;
	default:
		break;
	}

	uint32_t i;
	switch (request->type) {
	case BHC_UNKNOWN:
	case BHC_PING:
	case BHC_PREFERRED_CORES:
	case BHC_SET_MESSAGE_INTERVAL:
		break;
	case BHC_SYSTEM:
		if (core->platform(core) == mPLATFORM_GBA) {
			request->system = "GBA";
		} else if (core->platform(core) == mPLATFORM_GB) {
			request->system = "GB";
			if (_findDomain(core, "ROM", &domain) && _domainRead8(core, &domain, 0x143) == 0xC0) {
				request->system = "GBC";
			}
		}
		break;
	case BHC_HASH: {
		uint32_t crc32 = 0;
		core->checksum(core, &crc32, mCHECKSUM_CRC32);
		request->value = crc32;
		break;
	}
	case BHC_MEMORY_SIZE:
		request->value = domain.bus ? domain.busSize : domain.block->size;
		break;
	case BHC_GUARD:
		request->guardPassed = true;
		for (i = 0; i < request->dataSize; ++i) {
			if (_domainRead8(core, &domain, request->address + i) != request->data[i]) {
				request->guardPassed = false;
				break;
			}
		}
		break;
	case BHC_LOCK:
		server->locked = true;
		break;
	case BHC_UNLOCK:
		server->locked = false;
		break;
	case BHC_READ:
		request->result = malloc(request->size ? request->size : 1);
		for (i = 0; i < request->size; ++i) {
			request->result[i] = _domainRead8(core, &domain, request->address + i);
		}
		break;
	case BHC_WRITE:
		for (i = 0; i < request->dataSize; ++i) {
			_domainWrite8(core, &domain, request->address + i, request->data[i]);
		}
		break;
	case BHC_DISPLAY_MESSAGE:
		mLOG(BHC, INFO, "%s", request->text ? request->text : "");
		break;
	}
}

static void _runBatch(struct mBHCServer* server) {
	struct BHCRequest* failedGuard = NULL;
	size_t i;
	for (i = 0; i < server->batchSize; ++i) {
		struct BHCRequest* request = &server->batch[i];
		if (failedGuard) {
			request->skipped = true;
			continue;
		}
		if (request->error) {
			continue;
		}
		_runRequest(server, request);
		if (request->type == BHC_GUARD && !request->error && !request->guardPassed) {
			failedGuard = request;
		}
	}
}

static void _frameEnded(void* context) {
	struct mBHCServer* server = context;
	MutexLock(&server->mutex);
	int64_t deadline = _nowMs() + BHC_TIMEOUT_MS;
	while (true) {
		if (server->batchPending) {
			_runBatch(server);
			server->batchPending = false;
			ConditionWake(&server->batchDone);
			deadline = _nowMs() + BHC_TIMEOUT_MS;
		}
		if (!server->locked || !server->connected || server->stop) {
			break;
		}
		if (_nowMs() >= deadline) {
			mLOG(BHC, WARN, "Timed out waiting for unlock");
			server->locked = false;
			break;
		}
		ConditionWaitTimed(&server->batchReady, &server->mutex, BHC_WAIT_SLICE_MS);
	}
	MutexUnlock(&server->mutex);
}

static void _formatResponse(struct mBHCServer* server, struct BHCRequest* batch, size_t size) {
	server->outLength = 0;
	_outAppend(server, "[");
	const struct BHCRequest* failedGuard = NULL;
	size_t i;
	for (i = 0; i < size; ++i) {
		const struct BHCRequest* request = &batch[i];
		if (request->skipped) {
			request = failedGuard;
		}
		if (i) {
			_outAppend(server, ",");
		}
		if (request->error) {
			_outAppend(server, "{\"type\":\"ERROR\",\"err\":");
			_outString(server, request->error);
			_outAppend(server, "}");
			continue;
		}
		_outAppend(server, "{\"type\":\"");
		_outAppend(server, _bhcTypes[request->type].response);
		_outAppend(server, "\"");
		switch (request->type) {
		case BHC_SYSTEM:
			_outAppend(server, ",\"value\":");
			if (request->system) {
				_outString(server, request->system);
			} else {
				_outAppend(server, "null");
			}
			break;
		case BHC_PREFERRED_CORES:
			_outAppend(server, ",\"value\":{}");
			break;
		case BHC_HASH:
			_outPrintf(server, ",\"value\":\"%08x\"", (uint32_t) request->value);
			break;
		case BHC_MEMORY_SIZE:
			_outPrintf(server, ",\"value\":%llu", (unsigned long long) request->value);
			break;
		case BHC_GUARD:
			_outPrintf(server, ",\"address\":%u,\"value\":%s", request->address, request->guardPassed ? "true" : "false");
			if (!request->guardPassed) {
				failedGuard = request;
			}
			break;
		case BHC_READ:
			_outAppend(server, ",\"value\":");
			_outBase64(server, request->result, request->size);
			break;
		default:
			break;
		}
		_outAppend(server, "}");
	}
	_outAppend(server, "]\n");
}

static bool _sendAll(struct mBHCServer* server, const char* data, size_t size) {
	int waited = 0;
	while (size) {
		ssize_t sent = SocketSend(server->client, data, size);
		if (sent > 0) {
			data += sent;
			size -= sent;
			waited = 0;
			continue;
		}
		if (sent < 0 && !SocketWouldBlock()) {
			return false;
		}
		if (waited >= BHC_TIMEOUT_MS || server->stop) {
			return false;
		}
		Socket writes[1] = { server->client };
		SocketPoll(1, NULL, writes, NULL, BHC_POLL_MS);
		waited += BHC_POLL_MS;
	}
	return true;
}

static bool _submitBatch(struct mBHCServer* server, struct BHCRequest* batch, size_t size) {
	MutexLock(&server->mutex);
	server->batch = batch;
	server->batchSize = size;
	server->batchPending = true;
	ConditionWake(&server->batchReady);
	while (server->batchPending && !server->stop) {
		ConditionWaitTimed(&server->batchDone, &server->mutex, BHC_WAIT_SLICE_MS);
	}
	bool done = !server->batchPending;
	server->batchPending = false;
	server->batch = NULL;
	server->batchSize = 0;
	MutexUnlock(&server->mutex);
	return done;
}

static bool _handleLine(struct mBHCServer* server, char* line) {
	if (strcmp(line, "VERSION") == 0) {
		return _sendAll(server, BHC_SCRIPT_VERSION "\n", strlen(BHC_SCRIPT_VERSION) + 1);
	}

	struct json_object* root = json_tokener_parse(line);
	if (!root || !json_object_is_type(root, json_type_array)) {
		mLOG(BHC, WARN, "Malformed request");
		json_object_put(root);
		return false;
	}
	size_t size = json_object_array_length(root);
	struct BHCRequest* batch = calloc(size ? size : 1, sizeof(*batch));
	size_t i;
	for (i = 0; i < size; ++i) {
		_parseRequest(&batch[i], json_object_array_get_idx(root, i));
	}
	json_object_put(root);

	bool ok = _submitBatch(server, batch, size);
	if (ok) {
		_formatResponse(server, batch, size);
		ok = _sendAll(server, server->out, server->outLength);
	}
	_freeBatch(batch, size);
	return ok;
}

static bool _receive(struct mBHCServer* server) {
	while (true) {
		if (server->inCapacity - server->inLength < BHC_RECV_CHUNK + 1) {
			server->inCapacity = server->inCapacity ? server->inCapacity * 2 : BHC_RECV_CHUNK * 2;
			server->in = realloc(server->in, server->inCapacity);
		}
		ssize_t received = SocketRecv(server->client, &server->in[server->inLength], BHC_RECV_CHUNK);
		if (received > 0) {
			server->inLength += received;
			continue;
		}
		if (received < 0 && SocketWouldBlock()) {
			break;
		}
		return false;
	}

	size_t start = 0;
	while (true) {
		char* newline = memchr(&server->in[start], '\n', server->inLength - start);
		if (!newline) {
			break;
		}
		*newline = '\0';
		size_t end = newline - server->in;
		if (end > start && server->in[end - 1] == '\r') {
			server->in[end - 1] = '\0';
		}
		if (server->in[start] && !_handleLine(server, &server->in[start])) {
			return false;
		}
		start = end + 1;
	}
	memmove(server->in, &server->in[start], server->inLength - start);
	server->inLength -= start;
	return true;
}

static void _dropClient(struct mBHCServer* server, const char* reason) {
	SocketClose(server->client);
	server->client = INVALID_SOCKET;
	server->inLength = 0;
	MutexLock(&server->mutex);
	server->connected = false;
	server->locked = false;
	ConditionWake(&server->batchReady);
	MutexUnlock(&server->mutex);
	mLOG(BHC, INFO, "Client disconnected: %s", reason);
}

static bool _openListener(struct mBHCServer* server) {
	int port;
	for (port = BHC_PORT_FIRST; port < BHC_PORT_FIRST + BHC_PORT_COUNT; ++port) {
		Socket socket = SocketOpenTCP(port, NULL);
		if (SOCKET_FAILED(socket)) {
			continue;
		}
		if (SOCKET_FAILED(SocketListen(socket, 1))) {
			SocketClose(socket);
			continue;
		}
		server->listener = socket;
		mLOG(BHC, INFO, "Waiting for client on port %i", port);
		return true;
	}
	return false;
}

static THREAD_ENTRY _networkThread(void* context) {
	struct mBHCServer* server = context;
	ThreadSetName("BizHawk Client server");
	int idle = 0;
	while (!server->stop) {
		if (SOCKET_FAILED(server->client)) {
			if (SOCKET_FAILED(server->listener) && !_openListener(server)) {
				int64_t retry = _nowMs() + 1000;
				MutexLock(&server->mutex);
				while (!server->stop && _nowMs() < retry) {
					ConditionWaitTimed(&server->batchReady, &server->mutex, BHC_WAIT_SLICE_MS);
				}
				MutexUnlock(&server->mutex);
				continue;
			}
			Socket reads[1] = { server->listener };
			if (SocketPoll(1, reads, NULL, NULL, BHC_POLL_MS) <= 0 || reads[0] != server->listener) {
				continue;
			}
			Socket client = SocketAccept(server->listener, NULL);
			if (SOCKET_FAILED(client)) {
				continue;
			}
			SocketSetBlocking(client, false);
			SocketSetTCPPush(client, 1);
			SocketClose(server->listener);
			server->listener = INVALID_SOCKET;
			server->client = client;
			idle = 0;
			MutexLock(&server->mutex);
			server->connected = true;
			MutexUnlock(&server->mutex);
			mLOG(BHC, INFO, "Client connected");
			continue;
		}

		Socket reads[1] = { server->client };
		int result = SocketPoll(1, reads, NULL, NULL, BHC_POLL_MS);
		if (result < 0) {
			_dropClient(server, "poll failed");
		} else if (result > 0 && reads[0] == server->client) {
			idle = 0;
			if (!_receive(server)) {
				_dropClient(server, "connection closed");
			}
		} else {
			idle += BHC_POLL_MS;
			if (idle >= BHC_TIMEOUT_MS) {
				_dropClient(server, "timed out");
			}
		}
	}
	if (!SOCKET_FAILED(server->client)) {
		SocketClose(server->client);
		server->client = INVALID_SOCKET;
	}
	if (!SOCKET_FAILED(server->listener)) {
		SocketClose(server->listener);
		server->listener = INVALID_SOCKET;
	}
	THREAD_EXIT(0);
}

struct mBHCServer* mBHCServerCreate(struct mCore* core) {
	struct mBHCServer* server = calloc(1, sizeof(*server));
	server->core = core;
	server->listener = INVALID_SOCKET;
	server->client = INVALID_SOCKET;
	MutexInit(&server->mutex);
	ConditionInit(&server->batchReady);
	ConditionInit(&server->batchDone);

	server->callbacks.context = server;
	server->callbacks.videoFrameEnded = _frameEnded;
	core->addCoreCallbacks(core, &server->callbacks);

#ifdef __3DS__
	// Core 2 only exists on the New 3DS
	server->thread = threadCreate(_networkThread, server, 0x8000, 0x18, 2, false);
	if (!server->thread) {
		server->thread = threadCreate(_networkThread, server, 0x8000, 0x18, 1, false);
	}
	bool started = server->thread;
#else
	bool started = !ThreadCreate(&server->thread, _networkThread, server);
#endif
	if (!started) {
		mLOG(BHC, ERROR, "Could not start network thread");
		core->removeCoreCallbacks(core, &server->callbacks);
		ConditionDeinit(&server->batchDone);
		ConditionDeinit(&server->batchReady);
		MutexDeinit(&server->mutex);
		free(server);
		return NULL;
	}
	return server;
}

void mBHCServerDestroy(struct mBHCServer* server) {
	if (!server) {
		return;
	}
	server->core->removeCoreCallbacks(server->core, &server->callbacks);
	MutexLock(&server->mutex);
	server->stop = true;
	ConditionWake(&server->batchReady);
	ConditionWake(&server->batchDone);
	MutexUnlock(&server->mutex);
	ThreadJoin(&server->thread);
	ConditionDeinit(&server->batchDone);
	ConditionDeinit(&server->batchReady);
	MutexDeinit(&server->mutex);
	free(server->in);
	free(server->out);
	free(server);
}
