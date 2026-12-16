/*
 * Authored by Alex Hultman, 2018-2026.
 * Intellectual property of third-party.

 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at

 *     http://www.apache.org/licenses/LICENSE-2.0

 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#ifndef UWS_HTTPCONTEXT_H
#define UWS_HTTPCONTEXT_H

/* This class defines the main behavior of HTTP and emits various events */

#include "Loop.h"
#include "HttpContextData.h"
#include "HttpResponseData.h"
#include "AsyncSocket.h"
#include "WebSocketData.h"

#include <string_view>
#include <iostream>
#include "MoveOnlyFunction.h"

namespace uWS {
template<bool> struct HttpResponse;

template <bool SSL>
struct HttpContext {
    template<bool> friend struct TemplatedApp;
    template<bool> friend struct HttpResponse;
private:
    HttpContext() = delete;

    /* Maximum delay allowed until an HTTP connection is terminated due to outstanding request or rejected data (slow loris protection) */
    static const int HTTP_IDLE_TIMEOUT_S = 10;

    /* Minimum allowed receive throughput per second (clients uploading less than 16kB/sec get dropped) */
    static const int HTTP_RECEIVE_THROUGHPUT_BYTES = 16 * 1024;

    us_loop_t *getLoop() {
        return us_socket_context_loop(SSL, getSocketContext());
    }

    us_socket_context_t *getSocketContext() {
        return (us_socket_context_t *) this;
    }

    static us_socket_context_t *getSocketContext(us_socket_t *s) {
        return (us_socket_context_t *) us_socket_context(SSL, s);
    }

    HttpContextData<SSL> *getSocketContextData() {
        return (HttpContextData<SSL> *) us_socket_context_ext(SSL, getSocketContext());
    }

    static HttpContextData<SSL> *getSocketContextDataS(us_socket_t *s) {
        return (HttpContextData<SSL> *) us_socket_context_ext(SSL, getSocketContext(s));
    }

    static bool headerNameEquals(std::string_view name, const char *expected) {
        size_t i = 0;
        for (; expected[i]; i++) {
            if (i >= name.length()) return false;
            char c = name[i];
            if (c >= 'A' && c <= 'Z') c = (char) (c + 32);
            if (c != expected[i]) return false;
        }
        return i == name.length();
    }

    static void *handleRequest(HttpContextData<SSL> *httpContextData, us_socket_t *s, HttpRequest *httpRequest) {
        us_socket_timeout(SSL, (us_socket_t *) s, 0);

        HttpResponseData<SSL> *httpResponseData = (HttpResponseData<SSL> *) us_socket_ext(SSL, (us_socket_t *) s);
        httpResponseData->offset = 0;

        /* queue while a response is in flight or while an earlier pipelined
         * request is still queued or collecting, so wire order always
         * matches request order even when the in-flight handler completes
         * between segmented writes. the request drainPending is currently
         * dispatching is exempt: it was already popped from the queue */
        bool mustQueue = (httpResponseData->state & HttpResponseData<SSL>::HTTP_RESPONSE_PENDING) ||
            !httpResponseData->pendingQueue.empty() || httpResponseData->isCollectingPendingBody;
        if (mustQueue && httpResponseData->expectingDrainedRequest &&
            !(httpResponseData->state & HttpResponseData<SSL>::HTTP_RESPONSE_PENDING)) {
            httpResponseData->expectingDrainedRequest = false;
            mustQueue = false;
        }
        if (mustQueue) {
            if (us_socket_is_closed(SSL, (us_socket_t *) s) || us_socket_is_shut_down(SSL, (us_socket_t *) s)) {
                return nullptr;
            }
            if (httpResponseData->pendingQueue.size() >= DFW_MAX_PIPELINE) {
            us_socket_close(SSL, (us_socket_t *) s, 0, nullptr);
            return nullptr;
            }

            PendingRequest pending;
            pending.head.reserve(256);
            pending.head.append(httpRequest->getCaseSensitiveMethod());
            pending.head.push_back(' ');
            pending.head.append(httpRequest->getFullUrl());
            pending.head.append(" HTTP/1.1\r\n", 11);
            for (auto [key, value] : *httpRequest) {
                if (!key.length()) break;
                /* decoded body is stored separately and re-emitted with a
                 * synthesized content-length at drain, so the framing
                 * headers of the original request must not be replayed */
                if (headerNameEquals(key, "transfer-encoding") || headerNameEquals(key, "content-length")) continue;
                pending.head.append(key);
                pending.head.append(": ", 2);
                pending.head.append(value);
                pending.head.append("\r\n", 2);
            }
            if (httpResponseData->pendingQueuedBytes + pending.head.length() + 32 > DFW_MAX_PIPELINE_BYTES) {
                us_socket_close(SSL, (us_socket_t *) s, 0, nullptr);
                return nullptr;
            }
            httpResponseData->pendingQueuedBytes += pending.head.length();
            httpResponseData->pendingQueue.push_back(std::move(pending));
            httpResponseData->isCollectingPendingBody = true;
            httpResponseData->received_bytes_per_timeout = 0;
            /* keep the idle timeout armed while the body is collected so a
             * stalled pipelined upload cannot hold the socket forever */
            us_socket_timeout(SSL, (us_socket_t *) s, HTTP_IDLE_TIMEOUT_S);
            return s;
        }

        /* dispatch point: only now reset per-request tracking, never when a
         * request is merely queued, or parsing a pipelined successor would
         * wipe the in-flight handler's security header tracking */
        httpResponseData->securityHeadersSeen = 0;
        httpResponseData->state = HttpResponseData<SSL>::HTTP_RESPONSE_PENDING;

        (void) httpRequest;

        auto *selectedRouter = &httpContextData->router;
        if constexpr (SSL) {
            void *domainRouter = us_socket_server_name_userdata(SSL, (struct us_socket_t *) s);
            if (domainRouter) {
                selectedRouter = (decltype(selectedRouter)) domainRouter;
            }
        }

        selectedRouter->getUserData() = {(HttpResponse<SSL> *) s, httpRequest};
        if (!selectedRouter->route(httpRequest->getCaseSensitiveMethod(), httpRequest->getUrl())) {
            us_socket_close(SSL, (us_socket_t *) s, 0, nullptr);
            return nullptr;
        }

        if (httpContextData->upgradedWebSocket) {
            return nullptr;
        }

        if (us_socket_is_closed(SSL, (struct us_socket_t *) s)) {
            return nullptr;
        }

        if (us_socket_is_shut_down(SSL, (us_socket_t *) s)) {
            return nullptr;
        }

        if (!((HttpResponse<SSL> *) s)->hasResponded() && !httpResponseData->onAborted) {
            std::cerr << "Error: Returning from a request handler without responding or attaching an abort handler is forbidden!"
                      << std::endl
                      << "\tMethod: \"" << httpRequest->getCaseSensitiveMethod() << "\"" << std::endl
                      << "\tURL: \"" << httpRequest->getUrl() << "\"" << std::endl;
            std::terminate();
        }

        if (!((HttpResponse<SSL> *) s)->hasResponded() && httpResponseData->inStream) {
            us_socket_timeout(SSL, (us_socket_t *) s, HTTP_IDLE_TIMEOUT_S);
        }

        return s;
    }

    static void *handleData(HttpResponseData<SSL> *httpResponseData, void *user, std::string_view data, uint64_t maxRemainingBodyLength) {
        if (httpResponseData->isCollectingPendingBody) {
            if (us_socket_is_closed(SSL, (us_socket_t *) user) || us_socket_is_shut_down(SSL, (us_socket_t *) user)) {
                httpResponseData->clearPendingQueue();
                return nullptr;
            }
            if (!httpResponseData->pendingQueue.empty() && data.length()) {
                if (httpResponseData->pendingQueuedBytes + data.length() > DFW_MAX_PIPELINE_BYTES) {
                    httpResponseData->clearPendingQueue();
                    us_socket_close(SSL, (us_socket_t *) user, 0, nullptr);
                    return nullptr;
                }
                httpResponseData->pendingQueue.back().body.append(data.data(), data.length());
                httpResponseData->pendingQueuedBytes += data.length();
                /* mirror the streaming throughput rule: only a client that
                 * keeps sending at a minimum rate earns a fresh timeout */
                httpResponseData->received_bytes_per_timeout += (unsigned int) data.length();
                if (httpResponseData->received_bytes_per_timeout >= HTTP_RECEIVE_THROUGHPUT_BYTES * HTTP_IDLE_TIMEOUT_S) {
                    us_socket_timeout(SSL, (struct us_socket_t *) user, HTTP_IDLE_TIMEOUT_S);
                    httpResponseData->received_bytes_per_timeout = 0;
                }
            }
            if (maxRemainingBodyLength == 0) {
                httpResponseData->isCollectingPendingBody = false;
                us_socket_timeout(SSL, (struct us_socket_t *) user, 0);
            }
            return user;
        }

        if (httpResponseData->inStream) {
            if (maxRemainingBodyLength == 0) {
                us_socket_timeout(SSL, (struct us_socket_t *) user, 0);
            } else {
                httpResponseData->received_bytes_per_timeout += (unsigned int) data.length();
                if (httpResponseData->received_bytes_per_timeout >= HTTP_RECEIVE_THROUGHPUT_BYTES * HTTP_IDLE_TIMEOUT_S) {
                    us_socket_timeout(SSL, (struct us_socket_t *) user, HTTP_IDLE_TIMEOUT_S);
                    httpResponseData->received_bytes_per_timeout = 0;
                }
            }

            httpResponseData->inStream(data, maxRemainingBodyLength);

            if (us_socket_is_closed(SSL, (struct us_socket_t *) user)) {
                return nullptr;
            }

            if (us_socket_is_shut_down(SSL, (us_socket_t *) user)) {
                return nullptr;
            }

            if (maxRemainingBodyLength == 0) {
                httpResponseData->inStream = nullptr;
            }
        }
        return user;
    }

    static void drainPending(us_socket_t *s) {
        HttpResponseData<SSL> *httpResponseData = (HttpResponseData<SSL> *) us_socket_ext(SSL, s);
        /* never drain a partially collected pipelined body: collection
         * completion reschedules the drain once the parser is idle */
        if (httpResponseData->isCollectingPendingBody) {
            httpResponseData->drainQueued = false;
            return;
        }
        if (httpResponseData->pendingQueue.empty()) {
            httpResponseData->drainQueued = false;
            return;
        }
        if (httpResponseData->state & HttpResponseData<SSL>::HTTP_RESPONSE_PENDING) {
            httpResponseData->drainQueued = false;
            return;
        }
        if (us_socket_is_closed(SSL, s) || us_socket_is_shut_down(SSL, s)) {
            httpResponseData->clearPendingQueue();
            httpResponseData->drainQueued = false;
            return;
        }

        HttpContextData<SSL> *httpContextData = getSocketContextDataS(s);

        PendingRequest pending = httpResponseData->pendingQueue.pop_front();
        size_t pendingBytes = pending.head.length() + pending.body.length();
        httpResponseData->pendingQueuedBytes -= httpResponseData->pendingQueuedBytes < pendingBytes ? httpResponseData->pendingQueuedBytes : pendingBytes;

        ((AsyncSocket<SSL> *) s)->cork();

        /* stack local so a handler that responds synchronously can never
         * free the buffer the parser is still consuming (markDone used to
         * reset the owning optional mid parse). move the head string into
         * the parse buffer instead of copying it, then grow once for the
         * synthesized content-length line plus the decoded body */
        std::string raw = std::move(pending.head);
        raw.reserve(raw.length() + pending.body.length() + 40);
        raw.append("Content-Length: ");
        raw.append(std::to_string(pending.body.length()));
        raw.append("\r\n\r\n");
        raw.append(pending.body);
        /* ensure post padding room (parser fences at data[length] and data[length+1]) */
        raw.reserve(raw.length() + 16);
        char *buf = raw.data();
        unsigned int len = (unsigned int) raw.length();

        void *proxyParser = nullptr;
#ifdef UWS_WITH_PROXY
        proxyParser = &httpResponseData->proxyParser;
#endif

        httpContextData->isParsingHttp = true;
        httpResponseData->expectingDrainedRequest = true;
        auto [err, returnedSocket] = httpResponseData->consumePostPadded(buf, len, s, proxyParser,
            [httpContextData](void *s, HttpRequest *httpRequest) -> void * {
                return handleRequest(httpContextData, (us_socket_t *) s, httpRequest);
            },
            [httpResponseData](void *user, std::string_view data, uint64_t maxRemainingBodyLength) -> void * {
                return handleData(httpResponseData, user, data, maxRemainingBodyLength);
            });
        httpResponseData->expectingDrainedRequest = false;
        httpContextData->isParsingHttp = false;

        if (returnedSocket == FULLPTR) {
            us_socket_write(SSL, s, httpErrorResponses[err].data(), (int) httpErrorResponses[err].length(), false);
            us_socket_shutdown(SSL, s);
            us_socket_close(SSL, s, 0, nullptr);
            return;
        }

        if (returnedSocket != nullptr) {
            ((AsyncSocket<SSL> *) returnedSocket)->uncork();

            if (httpResponseData->state & HttpResponseData<SSL>::HTTP_CONNECTION_CLOSE) {
                if ((httpResponseData->state & HttpResponseData<SSL>::HTTP_RESPONSE_PENDING) == 0) {
                    if (((AsyncSocket<SSL> *) s)->getBufferedAmount() == 0) {
                        ((AsyncSocket<SSL> *) s)->shutdown();
                        ((AsyncSocket<SSL> *) s)->close();
                    }
                }
            }
        } else {
            ((AsyncSocket<SSL> *) s)->uncork();
        }

        if (!httpResponseData->pendingQueue.empty() &&
            !httpResponseData->isCollectingPendingBody &&
            !(httpResponseData->state & HttpResponseData<SSL>::HTTP_RESPONSE_PENDING) &&
            !us_socket_is_closed(SSL, s) &&
            !us_socket_is_shut_down(SSL, s)) {
            drainPending(s);
        } else {
            httpResponseData->drainQueued = false;
        }
    }

    static void scheduleDrain(us_socket_t *s) {
        HttpResponseData<SSL> *httpResponseData = (HttpResponseData<SSL> *) us_socket_ext(SSL, s);
        if (httpResponseData->pendingQueue.empty()) return;
        if (httpResponseData->isCollectingPendingBody) return;
        if (httpResponseData->state & HttpResponseData<SSL>::HTTP_RESPONSE_PENDING) return;
        if (httpResponseData->drainQueued) return;
        if (us_socket_is_closed(SSL, s) || us_socket_is_shut_down(SSL, s)) {
            httpResponseData->clearPendingQueue();
            return;
        }
        httpResponseData->drainQueued = true;
        drainPending(s);
    }

    /* Init the HttpContext by registering libusockets event handlers */
    HttpContext<SSL> *init() {
        /* Handle socket connections */
        us_socket_context_on_open(SSL, getSocketContext(), [](us_socket_t *s, int /*is_client*/, char *ip, int ip_length) {
            /* Any connected socket should timeout until it has a request */
            us_socket_timeout(SSL, s, HTTP_IDLE_TIMEOUT_S);

            /* Init socket ext */
            new (us_socket_ext(SSL, s)) HttpResponseData<SSL>;

#ifdef UWS_REMOTE_ADDRESS_USERSPACE
            /* Copy remote address into per-socket cache for later retrieval */
            AsyncSocketData<SSL> *asyncSocketData = (AsyncSocketData<SSL> *) us_socket_ext(SSL, s);
            if (ip_length > 0 && ip_length <= 16) {
                memcpy(asyncSocketData->remoteAddress, ip, (size_t) ip_length);
                asyncSocketData->remoteAddressLength = ip_length;
            } else {
                asyncSocketData->remoteAddressLength = 0;
            }
#else
            (void) ip;
            (void) ip_length;
#endif

            /* Call filter */
            HttpContextData<SSL> *httpContextData = getSocketContextDataS(s);
            for (auto &f : httpContextData->filterHandlers) {
                f((HttpResponse<SSL> *) s, 1);
            }

            return s;
        });

        /* Handle socket disconnections */
        us_socket_context_on_close(SSL, getSocketContext(), [](us_socket_t *s, int /*code*/, void */*reason*/) {
            /* Get socket ext */
            HttpResponseData<SSL> *httpResponseData = (HttpResponseData<SSL> *) us_socket_ext(SSL, s);

            /* Call filter */
            HttpContextData<SSL> *httpContextData = getSocketContextDataS(s);
            for (auto &f : httpContextData->filterHandlers) {
                f((HttpResponse<SSL> *) s, -1);
            }

            /* Signal broken HTTP request only if we have a pending request */
            if (httpResponseData->onAborted) {
                httpResponseData->onAborted();
            }

            httpResponseData->clearPendingQueue();

            /* Destruct socket ext */
            httpResponseData->~HttpResponseData<SSL>();

            return s;
        });

        /* Handle HTTP data streams */
        us_socket_context_on_data(SSL, getSocketContext(), [](us_socket_t *s, char *data, int length) {

            // total overhead is about 210k down to 180k
            // ~210k req/sec is the original perf with write in data
            // ~200k req/sec is with cork and formatting
            // ~190k req/sec is with http parsing
            // ~180k - 190k req/sec is with varying routing

            HttpContextData<SSL> *httpContextData = getSocketContextDataS(s);

            /* Do not accept any data while in shutdown state */
            if (us_socket_is_shut_down(SSL, (us_socket_t *) s)) {
                return s;
            }

            HttpResponseData<SSL> *httpResponseData = (HttpResponseData<SSL> *) us_socket_ext(SSL, s);

            /* Cork this socket */
            ((AsyncSocket<SSL> *) s)->cork();

            /* Mark that we are inside the parser now */
            httpContextData->isParsingHttp = true;

            // clients need to know the cursor after http parse, not servers!
            // how far did we read then? we need to know to continue with websocket parsing data? or?

            void *proxyParser = nullptr;
#ifdef UWS_WITH_PROXY
            proxyParser = &httpResponseData->proxyParser;
#endif

            /* The return value is entirely up to us to interpret. The HttpParser only care for whether the returned value is DIFFERENT or not from passed user */
            auto [err, returnedSocket] = httpResponseData->consumePostPadded(data, (unsigned int) length, s, proxyParser, [httpContextData](void *s, HttpRequest *httpRequest) -> void * {
                return handleRequest(httpContextData, (us_socket_t *) s, httpRequest);
            }, [httpResponseData](void *user, std::string_view data, uint64_t maxRemainingBodyLength) -> void * {
                return handleData(httpResponseData, user, data, maxRemainingBodyLength);
            });

            /* Mark that we are no longer parsing Http */
            httpContextData->isParsingHttp = false;

            /* If we got fullptr that means the parser wants us to close the socket from error (same as calling the errorHandler) */
            if (returnedSocket == FULLPTR) {
                /* For errors, we only deliver them "at most once". We don't care if they get halfways delivered or not. */
                us_socket_write(SSL, s, httpErrorResponses[err].data(), (int) httpErrorResponses[err].length(), false);
                us_socket_shutdown(SSL, s);
                /* Close any socket on HTTP errors */
                us_socket_close(SSL, s, 0, nullptr);
                /* This just makes the following code act as if the socket was closed from error inside the parser. */
                returnedSocket = nullptr;
            }

            /* We need to uncork in all cases, except for nullptr (closed socket, or upgraded socket) */
            if (returnedSocket != nullptr) {
                /* Timeout on uncork failure */
                auto [written, failed] = ((AsyncSocket<SSL> *) returnedSocket)->uncork();
                if (failed) {
                    /* All Http sockets timeout by this, and this behavior match the one in HttpResponse::cork */
                    /* Warning: both HTTP_IDLE_TIMEOUT_S and HTTP_TIMEOUT_S are 10 seconds and both are used the same */
                    ((AsyncSocket<SSL> *) s)->timeout(HTTP_IDLE_TIMEOUT_S);
                }

                /* We need to check if we should close this socket here now */
                if (httpResponseData->state & HttpResponseData<SSL>::HTTP_CONNECTION_CLOSE) {
                    if ((httpResponseData->state & HttpResponseData<SSL>::HTTP_RESPONSE_PENDING) == 0) {
                        if (((AsyncSocket<SSL> *) s)->getBufferedAmount() == 0) {
                            ((AsyncSocket<SSL> *) s)->shutdown();
                            /* We need to force close after sending FIN since we want to hinder
                             * clients from keeping to send their huge data */
                            ((AsyncSocket<SSL> *) s)->close();
                        }
                    }
                }

                /* parser is idle here, so a pipelined body whose collection
                 * finished during this read can drain safely */
                scheduleDrain(s);

                return (us_socket_t *) returnedSocket;
            }

            /* If we upgraded, check here (differ between nullptr close and nullptr upgrade) */
            if (httpContextData->upgradedWebSocket) {
                /* This path is only for upgraded websockets */
                AsyncSocket<SSL> *asyncSocket = (AsyncSocket<SSL> *) httpContextData->upgradedWebSocket;

                /* Uncork here as well (note: what if we failed to uncork and we then pub/sub before we even upgraded?) */
                auto [written, failed] = asyncSocket->uncork();

                /* If we succeeded in uncorking, check if we have sent WebSocket FIN */
                if (!failed) {
                    WebSocketData *webSocketData = (WebSocketData *) asyncSocket->getAsyncSocketData();
                    if (webSocketData->isShuttingDown) {
                        /* In that case, also send TCP FIN (this is similar to what we have in ws drain handler) */
                        asyncSocket->shutdown();
                    }
                }

                /* Reset upgradedWebSocket before we return */
                httpContextData->upgradedWebSocket = nullptr;

                /* Return the new upgraded websocket */
                return (us_socket_t *) asyncSocket;
            }

            /* It is okay to uncork a closed socket and we need to */
            ((AsyncSocket<SSL> *) s)->uncork();

            scheduleDrain(s);

            /* We cannot return nullptr to the underlying stack in any case */
            return s;
        });

        /* Handle HTTP write out (note: SSL_read may trigger this spuriously, the app need to handle spurious calls) */
        us_socket_context_on_writable(SSL, getSocketContext(), [](us_socket_t *s) {

            AsyncSocket<SSL> *asyncSocket = (AsyncSocket<SSL> *) s;
            HttpResponseData<SSL> *httpResponseData = (HttpResponseData<SSL> *) asyncSocket->getAsyncSocketData();

            /* Ask the developer to write data and return success (true) or failure (false), OR skip sending anything and return success (true). */
            if (httpResponseData->onWritable) {
                /* We are now writable, so hang timeout again, the user does not have to do anything so we should hang until end or tryEnd rearms timeout */
                us_socket_timeout(SSL, s, 0);

                /* We expect the developer to return whether or not write was successful (true).
                 * If write was never called, the developer should still return true so that we may drain. */
                bool success = httpResponseData->callOnWritable(httpResponseData->offset);

                /* The developer indicated that their onWritable failed. */
                if (!success) {
                    /* Skip testing if we can drain anything since that might perform an extra syscall */
                    return s;
                }

                /* We don't want to fall through since we don't want to mess with timeout.
                 * It makes little sense to drain any backpressure when the user has registered onWritable. */
                return s;
            }

            /* Drain any socket buffer, this might empty our backpressure and thus finish the request */
            /*auto [written, failed] = */asyncSocket->write(nullptr, 0, true, 0);

            /* Should we close this connection after a response - and is this response really done? */
            if (httpResponseData->state & HttpResponseData<SSL>::HTTP_CONNECTION_CLOSE) {
                if ((httpResponseData->state & HttpResponseData<SSL>::HTTP_RESPONSE_PENDING) == 0) {
                    if (asyncSocket->getBufferedAmount() == 0) {
                        asyncSocket->shutdown();
                        /* We need to force close after sending FIN since we want to hinder
                         * clients from keeping to send their huge data */
                        asyncSocket->close();
                    }
                }
            }

            /* Expect another writable event, or another request within the timeout */
            asyncSocket->timeout(HTTP_IDLE_TIMEOUT_S);

            return s;
        });

        /* Handle FIN, HTTP does not support half-closed sockets, so simply close */
        us_socket_context_on_end(SSL, getSocketContext(), [](us_socket_t *s) {

            /* We do not care for half closed sockets */
            AsyncSocket<SSL> *asyncSocket = (AsyncSocket<SSL> *) s;
            return asyncSocket->close();

        });

        /* Handle socket timeouts, simply close them so to not confuse client with FIN */
        us_socket_context_on_timeout(SSL, getSocketContext(), [](us_socket_t *s) {

            /* Force close rather than gracefully shutdown and risk confusing the client with a complete download */
            AsyncSocket<SSL> *asyncSocket = (AsyncSocket<SSL> *) s;
            return asyncSocket->close();

        });

        return this;
    }

public:
    /* Construct a new HttpContext using specified loop */
    static HttpContext *create(Loop *loop, us_socket_context_options_t options = {}) {
        HttpContext *httpContext;

        httpContext = (HttpContext *) us_create_socket_context(SSL, (us_loop_t *) loop, sizeof(HttpContextData<SSL>), options);

        if (!httpContext) {
            return nullptr;
        }

        /* Init socket context data */
        new ((HttpContextData<SSL> *) us_socket_context_ext(SSL, (us_socket_context_t *) httpContext)) HttpContextData<SSL>();
        return httpContext->init();
    }

    /* Destruct the HttpContext, it does not follow RAII */
    void free() {
        /* Destruct socket context data */
        HttpContextData<SSL> *httpContextData = getSocketContextData();
        httpContextData->~HttpContextData<SSL>();

        /* Free the socket context in whole */
        us_socket_context_free(SSL, getSocketContext());
    }

    void filter(MoveOnlyFunction<void(HttpResponse<SSL> *, int)> &&filterHandler) {
        getSocketContextData()->filterHandlers.emplace_back(std::move(filterHandler));
    }

    /* Register an HTTP route handler acording to URL pattern */
    void onHttp(std::string method, std::string pattern, MoveOnlyFunction<void(HttpResponse<SSL> *, HttpRequest *)> &&handler, bool upgrade = false) {
        HttpContextData<SSL> *httpContextData = getSocketContextData();

        /* Todo: This is ugly, fix */
        std::vector<std::string> methods;
        if (method == "*") {
            methods = {"*"};
        } else {
            methods = {method};
        }

        uint32_t priority = method == "*" ? httpContextData->currentRouter->LOW_PRIORITY : (upgrade ? httpContextData->currentRouter->HIGH_PRIORITY : httpContextData->currentRouter->MEDIUM_PRIORITY);

        /* If we are passed nullptr then remove this */
        if (!handler) {
            httpContextData->currentRouter->remove(methods[0], pattern, priority);
            return;
        }

        /* Record this route's parameter offsets */
        std::map<std::string, unsigned short, std::less<>> parameterOffsets;
        unsigned short offset = 0;
        for (unsigned int i = 0; i < pattern.length(); i++) {
            if (pattern[i] == ':') {
                i++;
                unsigned int start = i;
                while (i < pattern.length() && pattern[i] != '/') {
                    i++;
                }
                parameterOffsets[std::string(pattern.data() + start, i - start)] = offset;
                //std::cout << "<" << std::string(pattern.data() + start, i - start) << "> is offset " << offset;
                offset++;
            }
        }

        httpContextData->currentRouter->add(methods, pattern, [handler = std::move(handler), parameterOffsets = std::move(parameterOffsets)](auto *r) mutable {
            auto user = r->getUserData();
            user.httpRequest->setYield(false);
            user.httpRequest->setParameters(r->getParameters());
            user.httpRequest->setParameterOffsets(&parameterOffsets);

            handler(user.httpResponse, user.httpRequest);

            /* If any handler yielded, the router will keep looking for a suitable handler. */
            if (user.httpRequest->getYield()) {
                return false;
            }
            return true;
        }, priority);
    }

    /* Listen to port using this HttpContext */
    us_listen_socket_t *listen(const char *host, int port, int options) {
        return us_socket_context_listen(SSL, getSocketContext(), host, port, options, sizeof(HttpResponseData<SSL>));
    }

    /* Listen to unix domain socket using this HttpContext */
    us_listen_socket_t *listen(const char *path, int options) {
        return us_socket_context_listen_unix(SSL, getSocketContext(), path, options, sizeof(HttpResponseData<SSL>));
    }

    void onPreOpen(LIBUS_SOCKET_DESCRIPTOR (*handler)(struct us_socket_context_t *, LIBUS_SOCKET_DESCRIPTOR, char *, int)) {
        us_socket_context_on_pre_open(SSL, getSocketContext(), handler);
    }

    /* Adopt an externally accepted socket into this HttpContext */
    us_socket_t *adoptAcceptedSocket(LIBUS_SOCKET_DESCRIPTOR accepted_fd, char *ip, int ip_length) {
        return us_adopt_accepted_socket(SSL, getSocketContext(), accepted_fd, sizeof(HttpResponseData<SSL>), ip, ip_length);
    }
};

}

#endif // UWS_HTTPCONTEXT_H
