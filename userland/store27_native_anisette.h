#pragma once
/* The root daemon owns configuration access and the authenticated reference socket.
 * No caller-provided endpoint or nonce is accepted by the loopback route. */
static bool
rw_nac_read_all(int fd, void *buf, size_t len)
{
	uint8_t *p = (uint8_t *)buf;
	size_t off = 0u;
	while (off < len) {
		ssize_t nr = read(fd, p + off, len - off);
		if (nr < 0 && errno == EINTR) {
			continue;
		}
		if (nr <= 0) {
			return false;
		}
		off += (size_t)nr;
	}
	return true;
}

static bool
rw_nac_write_all(int fd, const void *buf, size_t len)
{
	const uint8_t *p = (const uint8_t *)buf;
	size_t off = 0u;
	while (off < len) {
		ssize_t nw = write(fd, p + off, len - off);
		if (nw < 0 && errno == EINTR) {
			continue;
		}
		if (nw <= 0) {
			return false;
		}
		off += (size_t)nw;
	}
	return true;
}

/* BEGIN NEZHA_NATIVE_ANISETTE_REFERENCE */
static NSDictionary *
rw_native_reference_reply(id parsed, NSString *nonce, uint64_t request, NSTimeInterval now)
{
	if (![parsed isKindOfClass:[NSDictionary class]]) return nil;
	NSDictionary *reply = parsed;
	id op = reply[@"op"], source = reply[@"source"], token = reply[@"nonce"];
	id number = reply[@"request"], generated = reply[@"generated"], values = reply[@"headers"];
	if (![op isKindOfClass:[NSString class]] || ![op isEqualToString:@"anisette-headers-reply"] ||
	    ![source isKindOfClass:[NSString class]] || ![source isEqualToString:@"native-macos-aos"] ||
	    ![token isKindOfClass:[NSString class]] || ![token isEqualToString:nonce] ||
	    ![number isKindOfClass:[NSNumber class]] ||
	    CFGetTypeID((__bridge CFTypeRef)number) == CFBooleanGetTypeID() ||
	    [number unsignedLongLongValue] != request || ![number isEqualToNumber:@(request)] ||
	    ![generated isKindOfClass:[NSNumber class]] || ![values isKindOfClass:[NSDictionary class]]) return nil;
	NSTimeInterval age = now - [generated doubleValue];
	if (age < -30 || age > 90) return nil;
	NSMutableDictionary *headers = [NSMutableDictionary dictionary];
	for (NSString *key in @[@"X-Apple-I-MD", @"X-Apple-I-MD-M", @"X-Apple-I-MD-LU", @"X-Apple-I-MD-RINFO"]) {
		id value = values[key];
		if (![value isKindOfClass:[NSString class]] || [(NSString *)value length] == 0) return nil;
		headers[key] = [value copy];
	}
	return headers;
}

static NSDictionary *
rw_native_reference_exchange(const rw_nac_signer_conf_t *conf)
{
	if (conf == NULL || !conf->bridge_enabled || conf->port == 0 || conf->nonce[0] == '\0') return nil;
	int fd = socket(AF_INET, SOCK_STREAM, 0);
	if (fd < 0) return nil;
	int one = 1;
	(void)setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
	int flags = fcntl(fd, F_GETFL, 0);
	if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) != 0) { close(fd); return nil; }
	struct sockaddr_in address;
	memset(&address, 0, sizeof(address));
	address.sin_len = sizeof(address);
	address.sin_family = AF_INET;
	address.sin_port = htons(conf->port);
	address.sin_addr.s_addr = conf->address;
	if (connect(fd, (struct sockaddr *)&address, sizeof(address)) != 0) {
		if (errno != EINPROGRESS) { close(fd); return nil; }
		struct pollfd ready = {fd, POLLOUT, 0};
		int rc;
		do { rc = poll(&ready, 1, 2000); } while (rc < 0 && errno == EINTR);
		int error = 0;
		socklen_t size = sizeof(error);
		if (rc <= 0 || getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &size) != 0 || error != 0) {
			close(fd); return nil;
		}
	}
	if (fcntl(fd, F_SETFL, flags) != 0) { close(fd); return nil; }
	struct timeval sendTimeout = {4, 0}, receiveTimeout = {8, 0};
	(void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &sendTimeout, sizeof(sendTimeout));
	(void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &receiveTimeout, sizeof(receiveTimeout));
	NSString *nonce = [NSString stringWithUTF8String:conf->nonce];
	uint64_t request = __atomic_add_fetch(&g_nac_req_seq, 1ULL, __ATOMIC_RELAXED);
	NSData *body = [NSJSONSerialization dataWithJSONObject:@{
	    @"op": @"anisette-headers", @"nonce": nonce, @"request": @(request)} options:0 error:nil];
	if (body == nil || body.length == 0 || body.length > 4096) { close(fd); return nil; }
	uint32_t length = htonl((uint32_t)body.length);
	if (!rw_nac_write_all(fd, &length, sizeof(length)) || !rw_nac_write_all(fd, body.bytes, body.length) ||
	    !rw_nac_read_all(fd, &length, sizeof(length))) { close(fd); return nil; }
	uint32_t count = ntohl(length);
	if (count == 0 || count > RW_NAC_SIGNER_MAX_REPLY_BYTES) { close(fd); return nil; }
	NSMutableData *data = [NSMutableData dataWithLength:count];
	if (data == nil || !rw_nac_read_all(fd, data.mutableBytes, count)) { close(fd); return nil; }
	close(fd);
	id reply = [NSJSONSerialization JSONObjectWithData:data options:0 error:nil];
	return rw_native_reference_reply(reply, nonce, request, [NSDate.date timeIntervalSince1970]);
}

static NSDictionary *
rw_fetch_native_reference_headers(void)
{
	rw_nac_signer_conf_t conf;
	rw_read_cached_nac_conf(&conf);
	NSDictionary *headers = nil;
	if (conf.bridge_enabled && conf.port <= 65533) {
		conf.port += 2;
		headers = rw_native_reference_exchange(&conf);
	}
	static uint32_t count;
	if (__atomic_fetch_add(&count, 1, __ATOMIC_RELAXED) < 8) {
		rw_log("[redwood_anisetted] native Anisette reference configured=%d ok=%d mid_len=%lu otp_len=%lu lu_len=%lu\n",
		    conf.bridge_enabled ? 1 : 0, headers != nil ? 1 : 0,
		    (unsigned long)[headers[@"X-Apple-I-MD-M"] length],
		    (unsigned long)[headers[@"X-Apple-I-MD"] length],
		    (unsigned long)[headers[@"X-Apple-I-MD-LU"] length]);
	}
	return headers;
}
/* END NEZHA_NATIVE_ANISETTE_REFERENCE */
