/*
 * Authored by Alex Hultman, 2018-2020.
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

#ifndef UWS_HTTPRESPONSEDATA_H
#define UWS_HTTPRESPONSEDATA_H

/* This data belongs to the HttpResponse */

#include "HttpParser.h"
#include "AsyncSocketData.h"
#include "ProxyParser.h"

#include "MoveOnlyFunction.h"
#include <vector>
#include <string>
#include <optional>

namespace uWS {

#ifndef DFW_MAX_PIPELINE
#define DFW_MAX_PIPELINE 32
#endif

/* total queued bytes (head plus decoded body) allowed per socket while a
 * pipelined request waits for the in-flight response. 16 MiB bounds memory
 * per socket regardless of request count, while staying well above normal
 * pipelined bodies so legitimate clients are unaffected */
#ifndef DFW_MAX_PIPELINE_BYTES
#define DFW_MAX_PIPELINE_BYTES (16 * 1024 * 1024)
#endif

struct PendingRequest {
    /* request line and headers without transfer-encoding or content-length
     * and without the final blank line. drain synthesizes content-length
     * from the decoded body size */
    std::string head;
    /* decoded body bytes (dechunked when the client used chunked encoding) */
    std::string body;
};

struct PipelineQueue {
    PendingRequest buffer[DFW_MAX_PIPELINE];
    size_t head = 0;
    size_t tail = 0;
    size_t count = 0;

    [[nodiscard]] bool empty() const noexcept {
        return count == 0;
    }

    [[nodiscard]] size_t size() const noexcept {
        return count;
    }

    bool push_back(PendingRequest &&req) noexcept {
        if (count >= DFW_MAX_PIPELINE) return false;
        buffer[tail] = std::move(req);
        tail = (tail + 1) % DFW_MAX_PIPELINE;
        count++;
        return true;
    }

    PendingRequest &front() noexcept {
        return buffer[head];
    }

    const PendingRequest &front() const noexcept {
        return buffer[head];
    }

    PendingRequest pop_front() noexcept {
        PendingRequest req = std::move(buffer[head]);
        head = (head + 1) % DFW_MAX_PIPELINE;
        count--;
        return req;
    }

    PendingRequest &back() noexcept {
        return buffer[(tail + DFW_MAX_PIPELINE - 1) % DFW_MAX_PIPELINE];
    }

    const PendingRequest &back() const noexcept {
        return buffer[(tail + DFW_MAX_PIPELINE - 1) % DFW_MAX_PIPELINE];
    }

    void clear() noexcept {
        for (size_t i = 0; i < count; i++) {
            buffer[(head + i) % DFW_MAX_PIPELINE].head.clear();
            buffer[(head + i) % DFW_MAX_PIPELINE].body.clear();
        }
        head = 0;
        tail = 0;
        count = 0;
    }
};

template <bool SSL>
struct HttpResponseData : AsyncSocketData<SSL>, HttpParser {
    template <bool> friend struct HttpResponse;
    template <bool> friend struct HttpContext;

    /* Drop every queued pipelined request and its byte accounting */
    void clearPendingQueue() {
        pendingQueue.clear();
        pendingQueuedBytes = 0;
        isCollectingPendingBody = false;
    }

    /* When we are done with a response we mark it like so */
    void markDone() {
        onAborted = nullptr;
        /* Also remove onWritable so that we do not emit when draining behind the scenes. */
        onWritable = nullptr;

        /* We are done with this request */
        state &= ~HttpResponseData<SSL>::HTTP_RESPONSE_PENDING;
    }

    /* Caller of onWritable. It is possible onWritable calls markDone so we need to borrow it.
     * It is also possible user code sets a new onWritable while running user registered onWritable. */
    bool callOnWritable(uintmax_t offset) {
        /* 1. Borrow the real callback */
        MoveOnlyFunction<bool(uintmax_t)> borrowedOnWritable = std::move(onWritable);
    
        /* 2. Setup the stack-based detection flag */
        bool placeholderReplaced = false;
    
        struct Sentinel {
            bool *replacedFlag;
            Sentinel(bool *f) : replacedFlag(f) {}

            Sentinel(Sentinel &&other) noexcept : replacedFlag(other.replacedFlag) {
                other.replacedFlag = nullptr; 
            }
            
            ~Sentinel() {
                if (replacedFlag) {
                    *replacedFlag = true;
                }
            }
    
            /* Delete copy to ensure move-only semantics */
            Sentinel(const Sentinel&) = delete;
            Sentinel& operator=(const Sentinel&) = delete;
        };
    
        /* 3. Set placeholder with the captured Sentinel */
        onWritable = [tracker = Sentinel(&placeholderReplaced)](uintmax_t) {
            return true;
        };
    
        /* 4. Run the borrowed callback */
        bool ret = borrowedOnWritable(offset);
    
        /* 
           5. If placeholderReplaced is STILL false, it means the lambda (and its Sentinel) 
           is still sitting inside 'onWritable'. If it's true, the lambda was destroyed 
           to make room for a new one.
        */
        if (!placeholderReplaced) {
            onWritable = std::move(borrowedOnWritable);
        }
    
        return ret;
    }
private:
    enum {
        HTTP_STATUS_CALLED = 1, // used
        HTTP_WRITE_CALLED = 2, // used
        HTTP_END_CALLED = 4, // used
        HTTP_RESPONSE_PENDING = 8, // used
        HTTP_CONNECTION_CLOSE = 16 // used
    };

    MoveOnlyFunction<bool(uintmax_t)> onWritable;
    MoveOnlyFunction<void()> onAborted;
    MoveOnlyFunction<void(std::string_view, uint64_t)> inStream; // onData
    uintmax_t offset = 0;

    unsigned int received_bytes_per_timeout = 0;

    /* security headers already written by the handler for this request:
     * bit 1 is x-content-type-options, bit 2 is x-frame-options */
    int securityHeadersSeen = 0;

    int state = 0;

    PipelineQueue pendingQueue;
    size_t pendingQueuedBytes = 0;

    bool drainQueued = false;
    bool isCollectingPendingBody = false;
    /* set by drainPending around its parse: the next handleRequest call is
     * the drained request itself and must dispatch, not re-queue, even
     * though later pipelined requests may still be waiting in the queue */
    bool expectingDrainedRequest = false;

#ifdef UWS_WITH_PROXY
    ProxyParser proxyParser;
#endif
};

}

#endif // UWS_HTTPRESPONSEDATA_H
