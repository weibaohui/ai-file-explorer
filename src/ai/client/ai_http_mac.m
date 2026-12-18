/*
 * ai_http_mac.m —— 用系统自带的 NSURLSession 发请求（ai_http.h）
 *
 * 不多装 libcurl：系统这一套会自己校验证书，也用不上别的功能。在后台线程上同步等结果。
 * 几条安全上的规矩都在这里落实：
 *   - 只发 https；http 只发本机回环地址上的（127.0.0.1、localhost、::1）
 *   - POST 不跟着重定向走：3xx 原样交给调用方，带着密钥的请求不会被转到别的机器上去；
 *     GET 不带密钥，允许跟到 https 或本机回环地址
 *   - 一次性的会话：不存 cookie、不读缓存、不带系统钥匙串里的证书和密码
 *   - 回答一边收一边数着，超过上限就断掉（不会被一个乱回的服务器撑爆内存）
 *   - 每隔 100 毫秒看一眼调用方有没有叫停
 */
#import <Foundation/Foundation.h>
#include "ai_http.h"
#include "../../base.h"
#include <string.h>

/* 网络出错的原因。界面全是中文，系统那句话跟着系统的语言走（英文系统上是英文），常见的几种自己写 */
static NSString *afe_say(NSError *err) {
    switch (err.code) {
    case NSURLErrorCannotFindHost:
    case NSURLErrorDNSLookupFailed:             return @"找不到这个主机（域名解析不出来），看看接口地址有没有打错";
    case NSURLErrorCannotConnectToHost:         return @"那个地址上没有服务在听（连接被拒绝）";
    case NSURLErrorNetworkConnectionLost:       return @"连接断了";
    case NSURLErrorNotConnectedToInternet:
    case NSURLErrorDataNotAllowed:              return @"这台电脑现在没有连上网";
    case NSURLErrorSecureConnectionFailed:
    case NSURLErrorServerCertificateUntrusted:
    case NSURLErrorServerCertificateHasBadDate:
    case NSURLErrorServerCertificateNotYetValid:
    case NSURLErrorClientCertificateRejected:   return @"安全连接（https）没有建起来";
    default:                                    return err.localizedDescription ?: @"网络出错";
    }
}

static bool afe_loopback(NSString *host);
static bool afe_url_allowed(NSURL *u);

@interface AFEHTTPDelegate : NSObject <NSURLSessionDataDelegate>
@property (atomic, strong) NSString *error;
@property (atomic) NSInteger status;
@property (atomic) NSInteger code;
@property (atomic) BOOL tooLarge;
@property (atomic) BOOL stopped;         /* 我们自己叫的 cancel（叫停、回答太长），不是网络出错 */
@property (atomic) BOOL statusError;
@property (atomic) BOOL callbackFailed;
@property (nonatomic) BOOL failOnHTTPStatus;
@property (nonatomic) BOOL followRedirects;
@property (nonatomic) BOOL keepBody;
@property (nonatomic) size_t maxBody;
@property (nonatomic) size_t received;
@property (nonatomic) dispatch_semaphore_t done;
@property (nonatomic) NSMutableData *data;     /* 只在会话自己的队列上碰 */
@property (nonatomic) bool (*onData)(void *ud, const char *bytes, size_t n);
@property (nonatomic) void *onDataUser;
@property (nonatomic) void (*postOnData)(void *ud, const char *bytes, size_t n);
@property (nonatomic) void *postOnDataUser;
@end

typedef struct {
    bool (*callback)(void *user, const char *bytes, size_t n);
    void *user;
    bool failed;
} afe_http_stream_context;

static bool afe_http_stream_forward(void *user, const char *bytes, size_t n) {
    afe_http_stream_context *context = user;
    if (!context->callback) return true;
    if (context->callback(context->user, bytes, n)) return true;
    context->failed = true;
    return false;
}

static bool afe_http_buffer_copy(void *user, const char *bytes, size_t n) {
    struct {
        char *out;
        size_t cap, used;
    } *buffer = user;
    if (buffer->used + n > buffer->cap) return false;
    memcpy(buffer->out + buffer->used, bytes, n);
    buffer->used += n;
    return true;
}

@implementation AFEHTTPDelegate

- (instancetype)init {
    if ((self = [super init])) {
        _data = [NSMutableData data];
        _code = AFE_HTTP_TRANSPORT;
        _keepBody = YES;
        _done = dispatch_semaphore_create(0);
    }
    return self;
}

- (void)URLSession:(NSURLSession *)session dataTask:(NSURLSessionDataTask *)dataTask
    didReceiveResponse:(NSURLResponse *)response
    completionHandler:(void (^)(NSURLSessionResponseDisposition))completionHandler {
    if ([response isKindOfClass:[NSHTTPURLResponse class]]) {
        self.status = (NSInteger)((NSHTTPURLResponse *)response).statusCode;
        self.statusError = self.failOnHTTPStatus && self.status >= 300;
    }
    completionHandler(NSURLSessionResponseAllow);
}

- (void)URLSession:(NSURLSession *)session dataTask:(NSURLSessionDataTask *)dataTask didReceiveData:(NSData *)data {
    self.received += data.length;
    if (self.keepBody) [self.data appendData:data];
    if (self.received > self.maxBody) {             /* 服务器想塞多少就塞多少：超过上限就不要了 */
        self.tooLarge = YES;
        self.stopped = YES;
        [dataTask cancel];
        return;
    }
    if (self.onData) {
        if (!self.onData(self.onDataUser, (const char *)data.bytes, (size_t)data.length)) {
            self.callbackFailed = YES;
            self.stopped = YES;
            [dataTask cancel];
        }
    } else if (self.postOnData) {
        self.postOnData(self.postOnDataUser, (const char *)data.bytes, (size_t)data.length);
    }
}

/* 重定向：普通 POST 不跟，服务器回的 3xx 原样交给调用方；GET 只跟到允许的地址 */
- (void)URLSession:(NSURLSession *)session task:(NSURLSessionTask *)task
    willPerformHTTPRedirection:(NSHTTPURLResponse *)response
    newRequest:(NSURLRequest *)request
    completionHandler:(void (^)(NSURLRequest *))completionHandler {
    if (self.followRedirects && afe_url_allowed(request.URL)) completionHandler(request);
    else completionHandler(nil);
}

- (void)URLSession:(NSURLSession *)session task:(NSURLSessionTask *)task didCompleteWithError:(NSError *)err {
    if (self.tooLarge) self.code = AFE_HTTP_TOO_LARGE;
    else if (self.stopped) self.code = AFE_HTTP_CANCELLED;
    else if (err) {
        if (err.code == NSURLErrorTimedOut) self.code = AFE_HTTP_TIMEOUT;
        else { self.code = AFE_HTTP_TRANSPORT; self.error = afe_say(err); }
    } else self.code = AFE_HTTP_OK;
    if (self.statusError && self.code == AFE_HTTP_OK) self.code = AFE_HTTP_TRANSPORT;
    dispatch_semaphore_signal(self.done);
}

@end

static bool afe_loopback(NSString *host) {
    if (!host) return NO;
    if ([host isEqualToString:@"localhost"] || [host isEqualToString:@"::1"] || [host isEqualToString:@"[::1]"]) return YES;
    if ([host hasPrefix:@"127."]) {                  /* 127.0.0.0/8 整一段都是本机：后面只许数字和点 */
        NSCharacterSet *digits = [NSCharacterSet characterSetWithCharactersInString:@"0123456789."];
        return [host rangeOfCharacterFromSet:digits.invertedSet].location == NSNotFound;
    }
    return NO;
}

static bool afe_url_allowed(NSURL *u) {
    if (!u) return NO;
    NSString *scheme = u.scheme.lowercaseString;
    bool https = [scheme isEqualToString:@"https"], http = [scheme isEqualToString:@"http"];
    if ((!https && !http) || u.host.length == 0 || u.user != nil || u.password != nil) return NO;
    if (http && !afe_loopback(u.host)) return NO;
    return YES;
}

bool afe_http_post(const char *url, const char *auth, const char *body, int timeout_s,
                   const volatile int *cancel, size_t max_body, afe_http_res *out) {
    return afe_http_post_ex(url, auth, body, timeout_s, cancel, max_body, out, NULL, NULL);
}

bool afe_http_post_ex(const char *url, const char *auth, const char *body, int timeout_s,
                      const volatile int *cancel, size_t max_body, afe_http_res *out,
                      void (*on_data)(void *ud, const char *bytes, size_t n), void *ud) {
    memset(out, 0, sizeof *out);
    out->code = AFE_HTTP_BAD_INPUT;
    @autoreleasepool {
        NSString *s = [NSString stringWithUTF8String:url ? url : ""];
        NSURL *u = [NSURL URLWithString:s];
        NSString *scheme = u.scheme.lowercaseString;
        bool https = [scheme isEqualToString:@"https"], http = [scheme isEqualToString:@"http"];
        if ((!https && !http) || u.host.length == 0 || (http && !afe_loopback(u.host)) ||
            u.user != nil || u.password != nil || u.query != nil || u.fragment != nil) {
            snprintf(out->error, sizeof out->error, "这个地址不能发请求：只认 https，本机回环地址上的 http 除外");
            return false;
        }
        if (timeout_s <= 0) timeout_s = 60;

        NSMutableURLRequest *req = [[NSMutableURLRequest alloc] initWithURL:u
            cachePolicy:NSURLRequestReloadIgnoringLocalCacheData timeoutInterval:timeout_s];
        req.HTTPMethod = @"POST";
        [req setValue:@"application/json" forHTTPHeaderField:@"Content-Type"];
        [req setValue:@"application/json" forHTTPHeaderField:@"Accept"];
        if (auth && *auth) [req setValue:[NSString stringWithUTF8String:auth] forHTTPHeaderField:@"Authorization"];
        size_t blen = body ? strlen(body) : 0;
        req.HTTPBody = [NSData dataWithBytes:body ? body : "" length:blen];

        /* 一次性的会话：不存 cookie、不用缓存、不带上系统里存的凭据 */
        NSURLSessionConfiguration *cfg = [NSURLSessionConfiguration ephemeralSessionConfiguration];
        cfg.timeoutIntervalForRequest = timeout_s;    /* 两个数据包之间最多等多久 */
        cfg.timeoutIntervalForResource = timeout_s;   /* 整个请求最多等多久：服务器一滴一滴地回也拖不住我们 */
        cfg.URLCache = nil;
        cfg.HTTPCookieStorage = nil;
        cfg.HTTPShouldSetCookies = NO;
        cfg.URLCredentialStorage = nil;

        AFEHTTPDelegate *d = [[AFEHTTPDelegate alloc] init];
        d.maxBody = max_body ? max_body : (1u << 20);
        d.postOnData = on_data;
        d.postOnDataUser = ud;
        NSURLSession *session = [NSURLSession sessionWithConfiguration:cfg delegate:d delegateQueue:nil];
        NSURLSessionDataTask *task = [session dataTaskWithRequest:req];
        [task resume];

        while (dispatch_semaphore_wait(d.done, dispatch_time(DISPATCH_TIME_NOW, 100 * NSEC_PER_MSEC)) != 0) {
            if (cancel && __atomic_load_n(cancel, __ATOMIC_RELAXED)) { d.stopped = YES; [task cancel]; }
        }
        [session finishTasksAndInvalidate];

        out->code = (int)d.code;
        out->status = (int)d.status;
        if (d.code == AFE_HTTP_CANCELLED) snprintf(out->error, sizeof out->error, "已叫停");
        else if (d.code == AFE_HTTP_TOO_LARGE) snprintf(out->error, sizeof out->error, "服务器的回答太长了");
        else if (d.code == AFE_HTTP_TIMEOUT) snprintf(out->error, sizeof out->error, "等太久，服务器没有回完");
        else if (d.code == AFE_HTTP_TRANSPORT && d.error) snprintf(out->error, sizeof out->error, "%s", d.error.UTF8String);
        if (out->code == AFE_HTTP_OK && d.data.length) {
            out->body = malloc(d.data.length + 1);
            if (out->body) {
                memcpy(out->body, d.data.bytes, d.data.length);
                out->body[d.data.length] = 0;
                out->body_len = d.data.length;
            }
        }
        return out->code == AFE_HTTP_OK;
    }
}

void afe_http_res_free(afe_http_res *r) {
    if (!r) return;
    free(r->body);
    r->body = NULL;
    r->body_len = 0;
}

/* GET：给扩展更新用。没有密钥，允许跟 Release 资产的重定向；普通 POST 的安全规矩不变。 */
static bool afe_http_get_common(const char *url, const char *auth, int timeout_s,
                                const volatile int *cancel, size_t max_body,
                                bool (*on_data)(void *ud, const char *bytes, size_t n), void *ud,
                                afe_http_res *out) {
    memset(out, 0, sizeof *out);
    out->code = AFE_HTTP_BAD_INPUT;
    @autoreleasepool {
        NSString *s = [NSString stringWithUTF8String:url ? url : ""];
        NSURL *u = [NSURL URLWithString:s];
        if (!afe_url_allowed(u)) {
            snprintf(out->error, sizeof out->error, "下载地址不合规矩");
            return false;
        }
        if (timeout_s <= 0) timeout_s = 60;
        NSMutableURLRequest *req = [[NSMutableURLRequest alloc] initWithURL:u
            cachePolicy:NSURLRequestReloadIgnoringLocalCacheData timeoutInterval:timeout_s];
        req.HTTPMethod = @"GET";
        if ([u.host.lowercaseString isEqualToString:@"api.github.com"])
            [req setValue:@"application/vnd.github+json" forHTTPHeaderField:@"Accept"];
        else [req setValue:@"*/*" forHTTPHeaderField:@"Accept"];
        if (auth && *auth) [req setValue:[NSString stringWithUTF8String:auth] forHTTPHeaderField:@"Authorization"];

        NSURLSessionConfiguration *cfg = [NSURLSessionConfiguration ephemeralSessionConfiguration];
        cfg.timeoutIntervalForRequest = timeout_s;
        cfg.timeoutIntervalForResource = timeout_s;
        cfg.URLCache = nil;
        cfg.HTTPCookieStorage = nil;
        cfg.HTTPShouldSetCookies = NO;
        cfg.URLCredentialStorage = nil;

        AFEHTTPDelegate *d = [[AFEHTTPDelegate alloc] init];
        d.maxBody = max_body ?: (1u << 20);
        d.failOnHTTPStatus = YES;
        d.followRedirects = YES;
        d.keepBody = NO;
        afe_http_stream_context context = { on_data, ud, false };
        d.onData = afe_http_stream_forward;
        d.onDataUser = &context;
        NSURLSession *session = [NSURLSession sessionWithConfiguration:cfg delegate:d delegateQueue:nil];
        NSURLSessionDataTask *task = [session dataTaskWithRequest:req];
        [task resume];

        while (dispatch_semaphore_wait(d.done, dispatch_time(DISPATCH_TIME_NOW, 100 * NSEC_PER_MSEC)) != 0) {
            if (cancel && __atomic_load_n(cancel, __ATOMIC_RELAXED)) { d.stopped = YES; [task cancel]; }
        }
        [session finishTasksAndInvalidate];

        out->code = (int)d.code;
        out->status = (int)d.status;
        if (context.failed) {
            out->code = AFE_HTTP_TRANSPORT;
            snprintf(out->error, sizeof out->error, "下载写入失败");
        } else if (d.status >= 300) {
            out->code = AFE_HTTP_TRANSPORT;
            snprintf(out->error, sizeof out->error, "下载失败：HTTP %ld", (long)d.status);
        } else if (out->code == AFE_HTTP_TOO_LARGE) {
            snprintf(out->error, sizeof out->error, "下载内容超过大小限制");
        } else if (out->code == AFE_HTTP_CANCELLED) {
            snprintf(out->error, sizeof out->error, "已取消");
        } else if (out->code == AFE_HTTP_TIMEOUT) {
            snprintf(out->error, sizeof out->error, "等太久，服务器没有回完");
        } else if (out->code == AFE_HTTP_TRANSPORT) {
            snprintf(out->error, sizeof out->error, "%s", d.error ? d.error.UTF8String : "下载失败");
        }
        return out->code == AFE_HTTP_OK;
    }
}

bool afe_http_get_to(const char *url, const char *auth, int timeout_s, const volatile int *cancel,
                     size_t max_body,
                     bool (*on_data)(void *ud, const char *bytes, size_t n), void *ud,
                     afe_http_res *out) {
    return afe_http_get_common(url, auth, timeout_s, cancel, max_body, on_data, ud, out);
}

bool afe_http_get_bytes(const char *url, const char *auth, int timeout_s, const volatile int *cancel,
                        size_t max_body, char *out, size_t cap, size_t *len, afe_http_res *res) {
    if (len) *len = 0;
    if (!out || cap < 2) {
        memset(res, 0, sizeof *res);
        res->code = AFE_HTTP_BAD_INPUT;
        snprintf(res->error, sizeof res->error, "下载缓冲太小");
        return false;
    }
    typedef struct {
        char *out;
        size_t cap, used;
    } afe_http_buffer_context;
    afe_http_buffer_context buffer_context = { out, cap - 1, 0 };
    afe_http_stream_context context = { afe_http_buffer_copy, &buffer_context, false };
    bool ok = afe_http_get_common(url, auth, timeout_s, cancel, AFE_MIN(max_body, cap - 1),
        afe_http_stream_forward, &context, res);
    size_t used = buffer_context.used;
    out[used] = 0;
    if (len) *len = used;
    return ok;
}
