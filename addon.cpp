/*
 * copyright 2019-2026 dstrn
 * licensed under the apache license, version 2.0
 * https://www.apache.org/licenses/LICENSE-2.0
 */

#include "App.h"
#include <v8.h>
#include <node.h>
#include <uv.h>
using namespace v8;

#include <string>
#include <string_view>
#include <array>
#include <vector>
#include <functional>
#include <unordered_map>
#include <algorithm>
#include <cstdio>
#include <cstring>

#include <openssl/bio.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/x509.h>

#if __has_include("dfws_version.h")
#include "dfws_version.h"
#endif
#ifndef DFWS_VERSION
#define DFWS_VERSION "0.21.0"
#endif

#include "Utilities.h"
#include "../uws_js/WebSocketWrapper.h"

struct DfwContext;

static inline std::string_view matchKnownContentType(Isolate *isolate, DfwContext *dfwCtx, Local<String> val);
static bool isRegisteredWsContext(DfwContext *ctx, void *wsContext, void *httpContext);
static void registerWsContext(DfwContext *ctx, void *app, void *httpContext, void *wsContext);
static void unregisterAppContexts(DfwContext *ctx, void *app);

static inline size_t copyStringUtf8(Isolate *isolate, Local<String> val, char *buf, size_t cap) {
    #if (V8_MAJOR_VERSION >= 13)
        return val->WriteUtf8V2(isolate, buf, cap);
    #else
        return (size_t)val->WriteUtf8(isolate, buf, (int)cap, nullptr, String::WriteOptions::NO_NULL_TERMINATION);
    #endif
}

static inline MaybeLocal<Value> callJsWithContext(Isolate *isolate, Local<Context> context, Local<Function> f, int argc, Local<Value> *argv) {
    v8::MicrotasksScope microtasksScope(context, v8::MicrotasksScope::kRunMicrotasks);
    return f->Call(context, context->Global(), argc, argv);
}

static inline Local<String> str(Isolate *isolate, const char *s) {
    Local<String> res;
    if (String::NewFromUtf8(isolate, s, NewStringType::kInternalized).ToLocal(&res)) {
        return res;
    }
    return String::Empty(isolate);
}

/* synchronous callback throws only: throws the callback schedules for later
 * (microtasks timers promises) never reach this wrapper and deliberately
 * surface through node uncaught handling instead of being swallowed */
static void reportCaughtJsError(Isolate *isolate, v8::TryCatch &tryCatch, const char *where) {
    Local<Value> exception = tryCatch.Exception();
    std::string message;
    if (!exception.IsEmpty()) {
        String::Utf8Value utf8(isolate, exception);
        if (*utf8) message = *utf8;
    }
    fprintf(stderr, "[dfws] %s callback threw: %s\n", where, message.empty() ? "(unknown error)" : message.c_str());
    tryCatch.Reset();
}

template<bool SSL>
static void closeUnrespondedHttpResponse(uWS::HttpResponse<SSL> *res) {
    if (!res || res->hasResponded()) return;
    /* flush corked bytes before closing: when the throwing handler was
     * dispatched by draining a pipelined queue inside the predecessor
     * corked response frame, the cork buffer still holds that completed
     * predecessor response and closing without uncorking would discard it */
    if (res->isCorked()) {
        res->uncork();
    }
    res->close();
}

template<bool SSL>
static void res_cork(const FunctionCallbackInfo<Value> &args) {
    Isolate *isolate = args.GetIsolate();
    auto *res = (uWS::HttpResponse<SSL> *)getInternalPointer(args.This());
    if (!res) return;
    if (args.Length() == 0 || !args[0]->IsFunction()) return;
    Local<Function> cb = Local<Function>::Cast(args[0]);
    Local<Object> resObject = args.This();
    res->cork([cb, isolate, res, resObject]() {
        v8::TryCatch tryCatch(isolate);
        MaybeLocal<Value> corkResult = cb->Call(isolate->GetCurrentContext(), isolate->GetCurrentContext()->Global(), 0, nullptr);
        (void)corkResult;
        if (tryCatch.HasCaught()) {
            reportCaughtJsError(isolate, tryCatch, "http cork");
            if (getInternalPointer(resObject) == (void *)res) {
                closeUnrespondedHttpResponse<SSL>(res);
            }
        }
    });
    args.GetReturnValue().Set(args.This());
}

template<bool SSL>
static void res_writeStatus(const FunctionCallbackInfo<Value> &args) {
    auto *res = (uWS::HttpResponse<SSL> *)getInternalPointer(args.This());
    if (!res) return;
    NativeString<true> data(args.GetIsolate(), args[0]);
    if (data.isInvalid(args)) return;
    res->writeStatus(data.getString());
    args.GetReturnValue().Set(args.This());
}

static inline Local<Value> normalizeHeaderVal(Local<Context> ctx, Local<Value> val) {
    if (val->IsNumber() || val->IsBigInt()) {
        return val->ToString(ctx).FromMaybe(val);
    }
    return val;
}

template<bool SSL>
static void res_writeHeader(const FunctionCallbackInfo<Value> &args) {
    auto *res = (uWS::HttpResponse<SSL> *)getInternalPointer(args.This());
    if (!res) return;
    NativeString<true> key(args.GetIsolate(), args[0]);
    if (key.isInvalid(args)) return;
    Local<Value> val = normalizeHeaderVal(args.GetIsolate()->GetCurrentContext(), args[1]);
    NativeString<true> value(args.GetIsolate(), val);
    if (value.isInvalid(args)) return;
    res->writeHeader(key.getString(), value.getString());
    args.GetReturnValue().Set(args.This());
}

template<bool SSL>
static void res_end(const FunctionCallbackInfo<Value> &args) {
    auto *res = (uWS::HttpResponse<SSL> *)getInternalPointer(args.This());
    if (!res) return;
    NativeString<true> data(args.GetIsolate(), args[0]);
    if (data.isInvalid(args)) return;
    bool closeConnection = args.Length() >= 2 && args[1]->BooleanValue(args.GetIsolate());
    setInternalPointer(args.This(), nullptr);
    res->end(data.getString(), closeConnection);
    args.GetReturnValue().Set(args.This());
}

template<bool SSL>
static void res_write(const FunctionCallbackInfo<Value> &args) {
    auto *res = (uWS::HttpResponse<SSL> *)getInternalPointer(args.This());
    if (!res) return;
    NativeString<true> data(args.GetIsolate(), args[0]);
    if (data.isInvalid(args)) return;
    bool ok = res->write(data.getString());
    args.GetReturnValue().Set(Boolean::New(args.GetIsolate(), ok));
}

template<bool SSL>
static void res_onAborted(const FunctionCallbackInfo<Value> &args) {
    Isolate *isolate = args.GetIsolate();
    auto *res = (uWS::HttpResponse<SSL> *)getInternalPointer(args.This());
    if (!res) return;
    if (args.Length() == 0 || !args[0]->IsFunction()) return;
    UniquePersistent<Function> p(isolate, Local<Function>::Cast(args[0]));
    UniquePersistent<Object> resObject(isolate, args.This());
    res->onAborted([p = std::move(p), resObject = std::move(resObject), isolate]() {
        HandleScope hs(isolate);
        setInternalPointer(Local<Object>::New(isolate, resObject), nullptr);
        v8::TryCatch tryCatch(isolate);
        CallJS(isolate, Local<Function>::New(isolate, p), 0, nullptr);
        if (tryCatch.HasCaught()) {
            reportCaughtJsError(isolate, tryCatch, "http onAborted");
        }
    });
    args.GetReturnValue().Set(args.This());
}

template<bool SSL>
static void res_onData(const FunctionCallbackInfo<Value> &args) {
    Isolate *isolate = args.GetIsolate();
    auto *res = (uWS::HttpResponse<SSL> *)getInternalPointer(args.This());
    if (!res) return;
    if (args.Length() == 0 || !args[0]->IsFunction()) return;
    UniquePersistent<Function> p(isolate, Local<Function>::Cast(args[0]));
    UniquePersistent<Object> resObject(isolate, args.This());
    res->onData([p = std::move(p), resObject = std::move(resObject), isolate, res](std::string_view data, bool last) {
        HandleScope hs(isolate);
        Local<ArrayBuffer> ab = ArrayBuffer_New(isolate, (void *)data.data(), data.length());
        Local<Value> argv[] = {ab, Boolean::New(isolate, last)};
        v8::TryCatch tryCatch(isolate);
        CallJS(isolate, Local<Function>::New(isolate, p), 2, argv);
        if (tryCatch.HasCaught()) {
            reportCaughtJsError(isolate, tryCatch, "http onData");
            Local<Object> resObj = Local<Object>::New(isolate, resObject);
            if (!resObj.IsEmpty() && getInternalPointer(resObj) == (void *)res) {
                closeUnrespondedHttpResponse<SSL>(res);
            }
        }
        ab->Detach();
    });
    args.GetReturnValue().Set(args.This());
}

template<bool SSL>
static void res_onWritable(const FunctionCallbackInfo<Value> &args) {
    Isolate *isolate = args.GetIsolate();
    auto *res = (uWS::HttpResponse<SSL> *)getInternalPointer(args.This());
    if (!res) return;
    if (args.Length() == 0 || !args[0]->IsFunction()) return;
    UniquePersistent<Function> p(isolate, Local<Function>::Cast(args[0]));
    UniquePersistent<Object> resObject(isolate, args.This());
    res->onWritable([p = std::move(p), resObject = std::move(resObject), isolate, res](size_t offset) -> bool {
        HandleScope hs(isolate);
        Local<Value> argv[] = {Number::New(isolate, offset)};
        v8::TryCatch tryCatch(isolate);
        MaybeLocal<Value> ret = CallJS(isolate, Local<Function>::New(isolate, p), 1, argv);
        if (tryCatch.HasCaught()) {
            reportCaughtJsError(isolate, tryCatch, "http onWritable");
            Local<Object> resObj = Local<Object>::New(isolate, resObject);
            if (!resObj.IsEmpty() && getInternalPointer(resObj) == (void *)res) {
                closeUnrespondedHttpResponse<SSL>(res);
            }
            return true;
        }
        if (ret.IsEmpty()) return true;
        return ret.ToLocalChecked()->BooleanValue(isolate);
    });
    args.GetReturnValue().Set(args.This());
}

template<bool SSL>
static void res_close(const FunctionCallbackInfo<Value> &args) {
    auto *res = (uWS::HttpResponse<SSL> *)getInternalPointer(args.This());
    if (!res) return;
    setInternalPointer(args.This(), nullptr);
    res->close();
    args.GetReturnValue().Set(args.This());
}

template<bool SSL>
static void res_getRemoteAddressAsText(const FunctionCallbackInfo<Value> &args) {
    Isolate *isolate = args.GetIsolate();
    auto *res = (uWS::HttpResponse<SSL> *)getInternalPointer(args.This());
    if (!res) return;
    std::string_view ip = res->getRemoteAddressAsText();
    args.GetReturnValue().Set(ArrayBuffer_NewCopy(isolate, (void *)ip.data(), ip.length()));
}

template<bool SSL>
static void res_upgrade(const FunctionCallbackInfo<Value> &args) {
    Isolate *isolate = args.GetIsolate();
    auto *res = (uWS::HttpResponse<SSL> *)getInternalPointer(args.This());
    if (!res) return;
    if (args.Length() < 5) {
        args.GetReturnValue().Set(isolate->ThrowException(v8::Exception::TypeError(str(isolate, "upgrade requires userData, secKey, secProtocol, secExtensions, and context"))));
        return;
    }
    if (!args[0]->IsObject()) {
        args.GetReturnValue().Set(isolate->ThrowException(v8::Exception::TypeError(str(isolate, "upgrade userData must be an object"))));
        return;
    }
    if (!args[4]->IsExternal()) {
        args.GetReturnValue().Set(isolate->ThrowException(v8::Exception::Error(str(isolate, "invalid websocket context"))));
        return;
    }
    void *contextPtr = External::Cast(*args[4])->Value();
    DfwContext *dfwCtx = (DfwContext *)External::Cast(*args.Data())->Value();
    void *httpContextPtr = (void *)us_socket_context(SSL, (us_socket_t *)res);
    if (!isRegisteredWsContext(dfwCtx, contextPtr, httpContextPtr)) {
        args.GetReturnValue().Set(isolate->ThrowException(v8::Exception::Error(str(isolate, "invalid websocket context"))));
        return;
    }
    NativeString secKey(isolate, args[1]);
    if (secKey.isInvalid(args)) return;
    NativeString secProto(isolate, args[2]);
    if (secProto.isInvalid(args)) return;
    NativeString secExt(isolate, args[3]);
    if (secExt.isInvalid(args)) return;
    auto *context = (struct us_socket_context_t *)contextPtr;
    setInternalPointer(args.This(), nullptr);
    UniquePersistent<Object> userData;
    userData.Reset(isolate, Local<Object>::Cast(args[0]));
    res->template upgrade<PerSocketData>({std::move(userData)},
         secKey.getString(), secProto.getString(), secExt.getString(), context);
}

template<bool SSL>
static void res_send(const FunctionCallbackInfo<Value> &args) {
    auto *res = (uWS::HttpResponse<SSL> *)getInternalPointer(args.This());
    if (!res) return;
    if (args.Length() < 3) return;

    Isolate *isolate = args.GetIsolate();
    DfwContext *dfwCtx = (DfwContext *)External::Cast(*args.Data())->Value();

    std::optional<NativeString<true>> statusStr;
    std::string_view statusView;
    Local<Value> statusArg = args[0];
    if (!statusArg.IsEmpty() && !statusArg->IsUndefined() && !statusArg->IsNull() && statusArg->IsString()) {
        Local<String> s = statusArg.As<String>();
        if (s->Length() > 0) {
            statusStr.emplace(isolate, statusArg);
            if (statusStr->isInvalid(args)) return;
            statusView = statusStr->getString();
        }
    }

    char bodyStackBuf[1024];
    std::optional<NativeString<true>> bodyNative;
    std::string_view bodyView;
    Local<Value> bodyArg = args[2];
    if (!bodyArg.IsEmpty() && bodyArg->IsString() && bodyArg.As<String>()->Length() <= 340) {
        size_t written = copyStringUtf8(isolate, bodyArg.As<String>(), bodyStackBuf, sizeof(bodyStackBuf));
        bodyView = std::string_view(bodyStackBuf, written);
    } else {
        bodyNative.emplace(isolate, bodyArg);
        if (bodyNative->isInvalid(args)) return;
        bodyView = bodyNative->getString();
    }

    bool closeConnection = args.Length() >= 4 && args[3]->BooleanValue(isolate);

    Local<Value> headersVal = args[1];

    setInternalPointer(args.This(), nullptr);

    if (!headersVal.IsEmpty() && headersVal->IsString()) {
        char ctBuf[384];
        Local<String> ctStrVal = headersVal.As<String>();
        std::string_view ctView = matchKnownContentType(isolate, dfwCtx, ctStrVal);
        std::optional<NativeString<true>> ctNative;
        if (ctView.empty() && ctStrVal->Length() > 0) {
            if (ctStrVal->Length() < 128) {
                size_t written = copyStringUtf8(isolate, ctStrVal, ctBuf, sizeof(ctBuf));
                ctView = std::string_view(ctBuf, written);
            } else {
                ctNative.emplace(isolate, headersVal);
                if (ctNative->isInvalid(args)) return;
                ctView = ctNative->getString();
            }
        }

        bool composedBlock = ctView.find("\r\n") != std::string_view::npos;

        auto writeResponse = [&]() {
            if (composedBlock) {
                if (statusView.length()) {
                    res->writeStatus(statusView);
                }
                res->writeRawHeaderBlock(ctView);
            } else {
                int missingSecurity = (~res->writtenSecurityHeaders()) & 3;
                if (!res->tryWriteComposedHeaderBlock(statusView, ctView, missingSecurity)) {
                    if (statusView.length()) {
                        res->writeStatus(statusView);
                    }
                    if (ctView.length()) {
                        res->writeHeader("Content-Type", ctView);
                    }
                    if (missingSecurity) {
                        res->writeSecurityDefaultHeaders(missingSecurity);
                    }
                }
            }
            res->end(bodyView, closeConnection);
        };

        if (res->isCorked()) {
            writeResponse();
        } else {
            res->cork(writeResponse);
        }
        args.GetReturnValue().Set(args.This());
        return;
    }

    if (headersVal.IsEmpty() || headersVal->IsNull() || headersVal->IsUndefined()) {
        auto writeResponse = [&]() {
            if (statusView.length()) {
                res->writeStatus(statusView);
            }
            res->end(bodyView, closeConnection);
        };

        if (res->isCorked()) {
            writeResponse();
        } else {
            res->cork(writeResponse);
        }
        args.GetReturnValue().Set(args.This());
        return;
    }

    if (headersVal->IsObject()) {
        Local<Context> ctx = isolate->GetCurrentContext();
        Local<Object> headersObj = Local<Object>::Cast(headersVal);

        auto writeResponse = [&]() {
            if (statusView.length()) {
                res->writeStatus(statusView);
            }
            v8::TryCatch tryCatch(isolate);
            Local<Array> propertyNames;
            if (headersObj->GetOwnPropertyNames(ctx).ToLocal(&propertyNames) && !tryCatch.HasCaught()) {
                uint32_t len = propertyNames->Length();
                for (uint32_t i = 0; i < len; ++i) {
                    if (tryCatch.HasCaught()) {
                        tryCatch.Reset();
                        continue;
                    }
                    Local<Value> keyVal;
                    if (!propertyNames->Get(ctx, i).ToLocal(&keyVal) || tryCatch.HasCaught()) {
                        tryCatch.Reset();
                        continue;
                    }
                    Local<Value> valVal;
                    if (!headersObj->Get(ctx, keyVal).ToLocal(&valVal) || tryCatch.HasCaught()) {
                        tryCatch.Reset();
                        continue;
                    }
                    NativeString<true> k(isolate, keyVal);
                    if (k.isInvalid(args)) {
                        tryCatch.Reset();
                        continue;
                    }

                    if (valVal->IsArray()) {
                        Local<Array> arr = Local<Array>::Cast(valVal);
                        uint32_t arrLen = arr->Length();
                        for (uint32_t j = 0; j < arrLen; ++j) {
                            if (tryCatch.HasCaught()) {
                                tryCatch.Reset();
                                continue;
                            }
                            Local<Value> itemVal;
                            if (!arr->Get(ctx, j).ToLocal(&itemVal) || tryCatch.HasCaught()) {
                                tryCatch.Reset();
                                continue;
                            }
                            itemVal = normalizeHeaderVal(ctx, itemVal);
                            NativeString<true> v(isolate, itemVal);
                            if (v.isInvalid(args)) {
                                tryCatch.Reset();
                                continue;
                            }
                            res->writeHeader(k.getString(), v.getString());
                        }
                    } else {
                        Local<Value> singleVal = normalizeHeaderVal(ctx, valVal);
                        NativeString<true> v(isolate, singleVal);
                        if (v.isInvalid(args)) {
                            tryCatch.Reset();
                            continue;
                        }
                        res->writeHeader(k.getString(), v.getString());
                    }
                }
            }
            res->end(bodyView, closeConnection);
        };

        if (res->isCorked()) {
            writeResponse();
        } else {
            res->cork(writeResponse);
        }
        args.GetReturnValue().Set(args.This());
        return;
    }

    auto writeResponse = [&]() {
        if (statusView.length()) {
            res->writeStatus(statusView);
        }
        res->end(bodyView, closeConnection);
    };

    if (res->isCorked()) {
        writeResponse();
    } else {
        res->cork(writeResponse);
    }
    args.GetReturnValue().Set(args.This());
}

template<bool SSL>
static Local<Object> createResTemplate(Isolate *isolate, Local<External> ext) {
    Local<FunctionTemplate> tpl = FunctionTemplate::New(isolate);
    tpl->SetClassName(str(isolate, "dfw.HttpResponse"));
    tpl->InstanceTemplate()->SetInternalFieldCount(1);
    auto pt = tpl->PrototypeTemplate();
    pt->Set(str(isolate, "cork"), FunctionTemplate::New(isolate, res_cork<SSL>));
    pt->Set(str(isolate, "writeStatus"), FunctionTemplate::New(isolate, res_writeStatus<SSL>));
    pt->Set(str(isolate, "writeHeader"), FunctionTemplate::New(isolate, res_writeHeader<SSL>));
    pt->Set(str(isolate, "end"), FunctionTemplate::New(isolate, res_end<SSL>));
    pt->Set(str(isolate, "send"), FunctionTemplate::New(isolate, res_send<SSL>, ext));
    pt->Set(str(isolate, "write"), FunctionTemplate::New(isolate, res_write<SSL>));
    pt->Set(str(isolate, "onAborted"), FunctionTemplate::New(isolate, res_onAborted<SSL>));
    pt->Set(str(isolate, "onData"), FunctionTemplate::New(isolate, res_onData<SSL>));
    pt->Set(str(isolate, "onWritable"), FunctionTemplate::New(isolate, res_onWritable<SSL>));
    pt->Set(str(isolate, "close"), FunctionTemplate::New(isolate, res_close<SSL>));
    pt->Set(str(isolate, "getRemoteAddressAsText"), FunctionTemplate::New(isolate, res_getRemoteAddressAsText<SSL>));
    pt->Set(str(isolate, "upgrade"), FunctionTemplate::New(isolate, res_upgrade<SSL>, ext));
    return tpl->GetFunction(isolate->GetCurrentContext()).ToLocalChecked()->NewInstance(isolate->GetCurrentContext()).ToLocalChecked();
}

/* request methods */

static void req_getMethod(const FunctionCallbackInfo<Value> &args) {
    Isolate *isolate = args.GetIsolate();
    auto *req = (uWS::HttpRequest *)getInternalPointer(args.This());
    if (!req) return;
    auto method = req->getMethod();
    args.GetReturnValue().Set(String::NewFromOneByte(isolate, (const uint8_t *)method.data(), NewStringType::kInternalized, method.length()).ToLocalChecked());
}

static void req_getUrl(const FunctionCallbackInfo<Value> &args) {
    Isolate *isolate = args.GetIsolate();
    auto *req = (uWS::HttpRequest *)getInternalPointer(args.This());
    if (!req) return;
    auto url = req->getUrl();
    args.GetReturnValue().Set(String::NewFromUtf8(isolate, url.data(), NewStringType::kNormal, url.length()).ToLocalChecked());
}

static void req_getQuery(const FunctionCallbackInfo<Value> &args) {
    Isolate *isolate = args.GetIsolate();
    auto *req = (uWS::HttpRequest *)getInternalPointer(args.This());
    if (!req) return;
    std::string_view query;
    if (args.Length() > 0 && args[0]->IsString()) {
        NativeString<true> key(isolate, args[0]);
        if (key.isInvalid(args)) return;
        query = req->getQuery(key.getString());
    } else {
        query = req->getQuery();
    }
    if (query.empty() || query.data() == nullptr) {
        args.GetReturnValue().Set(String::Empty(isolate));
        return;
    }
    args.GetReturnValue().Set(String::NewFromUtf8(isolate, query.data(), NewStringType::kNormal, query.length()).ToLocalChecked());
}

static void req_getHeader(const FunctionCallbackInfo<Value> &args) {
    Isolate *isolate = args.GetIsolate();
    auto *req = (uWS::HttpRequest *)getInternalPointer(args.This());
    if (!req) return;
    NativeString<true> key(isolate, args[0]);
    if (key.isInvalid(args)) return;
    std::string_view target = key.getString();
    auto first = req->getHeader(target);
    if (first.data() == nullptr) return;

    std::string combined;
    bool multi = false;
    bool seenFirst = false;
    const char *delim = (target == "cookie") ? "; " : ", ";

    for (auto p : *req) {
        if (p.first != target) continue;
        if (!seenFirst) {
            seenFirst = true;
            first = p.second;
            continue;
        }
        if (!multi) {
            multi = true;
            combined.reserve(first.length() + 2 + p.second.length());
            combined.append(first.data(), first.length());
        }
        combined.append(delim, 2);
        combined.append(p.second.data(), p.second.length());
    }

    if (multi) {
        args.GetReturnValue().Set(String::NewFromUtf8(isolate, combined.data(), NewStringType::kNormal, combined.length()).ToLocalChecked());
        return;
    }
    if (first.empty()) {
        args.GetReturnValue().Set(String::Empty(isolate));
        return;
    }
    args.GetReturnValue().Set(String::NewFromUtf8(isolate, first.data(), NewStringType::kNormal, first.length()).ToLocalChecked());
}

static void req_getHeaders(const FunctionCallbackInfo<Value> &args) {
    Isolate *isolate = args.GetIsolate();
    auto *req = (uWS::HttpRequest *)getInternalPointer(args.This());
    if (!req) return;
    Local<Context> context = isolate->GetCurrentContext();
    Local<Object> headers = Object::New(isolate);
    for (auto p : *req) {
        Local<String> key = String::NewFromOneByte(isolate, (const uint8_t *)p.first.data(), NewStringType::kNormal, p.first.length()).ToLocalChecked();
        Local<String> val = String::NewFromUtf8(isolate, p.second.data(), NewStringType::kNormal, p.second.length()).ToLocalChecked();

        bool hasProp = headers->HasOwnProperty(context, key).FromMaybe(false);
        if (!hasProp) {
            if (p.first == "set-cookie") {
                Local<Array> arr = Array::New(isolate, 1);
                arr->Set(context, 0, val).Check();
                headers->CreateDataProperty(context, key, arr).Check();
            } else {
                headers->CreateDataProperty(context, key, val).Check();
            }
            continue;
        }

        Local<Value> existing;
        if (!headers->Get(context, key).ToLocal(&existing)) continue;

        if (p.first == "set-cookie") {
            if (existing->IsArray()) {
                Local<Array> arr = Local<Array>::Cast(existing);
                arr->Set(context, arr->Length(), val).Check();
            } else {
                Local<Array> arr = Array::New(isolate, 2);
                arr->Set(context, 0, existing).Check();
                arr->Set(context, 1, val).Check();
                headers->Set(context, key, arr).Check();
            }
        } else {
            const char *delim = (p.first == "cookie") ? "; " : ", ";
            Local<String> delimStr = String::NewFromUtf8(isolate, delim, NewStringType::kNormal).ToLocalChecked();
            Local<String> joined = String::Concat(isolate, Local<String>::Cast(existing), delimStr);
            joined = String::Concat(isolate, joined, val);
            headers->Set(context, key, joined).Check();
        }
    }
    args.GetReturnValue().Set(headers);
}

static void req_forEach(const FunctionCallbackInfo<Value> &args) {
    Isolate *isolate = args.GetIsolate();
    auto *req = (uWS::HttpRequest *)getInternalPointer(args.This());
    if (!req) return;
    if (args.Length() == 0 || !args[0]->IsFunction()) return;
    Local<Function> cb = Local<Function>::Cast(args[0]);
    Local<Context> context = isolate->GetCurrentContext();
    Local<Value> global = context->Global();
    for (auto p : *req) {
        Local<Value> argv[] = {
            String::NewFromOneByte(isolate, (const uint8_t *)p.first.data(), NewStringType::kNormal, p.first.length()).ToLocalChecked(),
            String::NewFromUtf8(isolate, p.second.data(), NewStringType::kNormal, p.second.length()).ToLocalChecked()
        };
        if (cb->Call(context, global, 2, argv).IsEmpty()) return;
    }
}

static Local<Object> createReqTemplate(Isolate *isolate) {
    Local<FunctionTemplate> tpl = FunctionTemplate::New(isolate);
    tpl->SetClassName(str(isolate, "dfw.HttpRequest"));
    tpl->InstanceTemplate()->SetInternalFieldCount(1);
    auto pt = tpl->PrototypeTemplate();
    pt->Set(str(isolate, "getMethod"), FunctionTemplate::New(isolate, req_getMethod));
    pt->Set(str(isolate, "getUrl"), FunctionTemplate::New(isolate, req_getUrl));
    pt->Set(str(isolate, "getQuery"), FunctionTemplate::New(isolate, req_getQuery));
    pt->Set(str(isolate, "getHeader"), FunctionTemplate::New(isolate, req_getHeader));
    pt->Set(str(isolate, "getHeaders"), FunctionTemplate::New(isolate, req_getHeaders));
    pt->Set(str(isolate, "forEach"), FunctionTemplate::New(isolate, req_forEach));
    return tpl->GetFunction(isolate->GetCurrentContext()).ToLocalChecked()->NewInstance(isolate->GetCurrentContext()).ToLocalChecked();
}

/* app */

struct AppRefBase {
    virtual ~AppRefBase() = default;
    virtual void clear() = 0;
    virtual void disarmWeak() {}
};

struct DfwContext;

template<bool SSL>
struct AppRef : public AppRefBase {
    DfwContext *ctx;
    uWS::TemplatedApp<SSL> *app;
    Global<Object> persistent;

    void clear() override {
        persistent.ClearWeak();
        persistent.Reset();
    }

    void disarmWeak() override {
        persistent.ClearWeak();
    }
};

struct ListenSocketInfo {
    void *app;
    bool isSSL;
};

struct UrlCacheEntry {
    std::string url;
    UniquePersistent<String> val;
};

struct DfwContext {
    Isolate *isolate;
    uv_loop_t *loop = nullptr;
    UniquePersistent<Object> resTemplate;
    UniquePersistent<Object> sslResTemplate;
    UniquePersistent<Object> reqTemplate;
    UniquePersistent<Object> wsTemplate;
    UniquePersistent<Object> sslWsTemplate;
    UniquePersistent<FunctionTemplate> appTemplate;
    UniquePersistent<FunctionTemplate> sslAppTemplate;
    UniquePersistent<String> strMethodGet;
    UniquePersistent<String> strMethodPost;
    UniquePersistent<String> strMethodHead;
    UniquePersistent<String> strMethodPut;
    UniquePersistent<String> strMethodDelete;
    UniquePersistent<String> strMethodPatch;
    UniquePersistent<String> strMethodOptions;
    UniquePersistent<String> strEmpty;
    UniquePersistent<String> strJsonCt;
    UniquePersistent<String> strHtmlCt;
    UniquePersistent<String> strTextCt;
    std::array<UrlCacheEntry, 64> urlCache;
    std::vector<uWS::App *> apps;
    std::vector<uWS::SSLApp *> sslApps;
    std::unordered_map<void *, AppRefBase *> appRefs;
    std::unordered_map<void *, ListenSocketInfo> activeListenSockets;
    std::unordered_map<void *, void *> wsContextOwners;
    std::unordered_map<void *, void *> httpContextOwners;
    std::vector<struct CloseAsyncData *> closeAsyncPending;
    std::vector<struct DeferredAppCloseBase *> deferredCloses;
};

static bool isRegisteredWsContext(DfwContext *ctx, void *wsContext, void *httpContext) {
    if (!ctx || !wsContext || !httpContext) return false;
    auto wsIt = ctx->wsContextOwners.find(wsContext);
    auto httpIt = ctx->httpContextOwners.find(httpContext);
    return wsIt != ctx->wsContextOwners.end() && httpIt != ctx->httpContextOwners.end() && wsIt->second == httpIt->second;
}

static void registerWsContext(DfwContext *ctx, void *app, void *httpContext, void *wsContext) {
    if (!ctx || !app || !httpContext || !wsContext) return;
    ctx->httpContextOwners[httpContext] = app;
    ctx->wsContextOwners[wsContext] = app;
}

static void unregisterAppContexts(DfwContext *ctx, void *app) {
    if (!ctx || !app) return;
    for (auto it = ctx->wsContextOwners.begin(); it != ctx->wsContextOwners.end();) {
        if (it->second == app) it = ctx->wsContextOwners.erase(it);
        else ++it;
    }
    for (auto it = ctx->httpContextOwners.begin(); it != ctx->httpContextOwners.end();) {
        if (it->second == app) it = ctx->httpContextOwners.erase(it);
        else ++it;
    }
}

static inline std::string_view matchKnownContentType(Isolate *isolate, DfwContext *dfwCtx, Local<String> val) {
    if (val->StrictEquals(dfwCtx->strJsonCt.Get(isolate))) return "application/json";
    if (val->StrictEquals(dfwCtx->strHtmlCt.Get(isolate))) return "text/html; charset=utf-8";
    if (val->StrictEquals(dfwCtx->strTextCt.Get(isolate))) return "text/plain; charset=utf-8";
    return {};
}

struct CloseAsyncData {
    uv_idle_t idle;
    Isolate *isolate;
    UniquePersistent<Function> cb;
    DfwContext *ctx;
};

static void close_async_cb(uv_idle_t *idle) {
    CloseAsyncData *data = (CloseAsyncData *)idle->data;
    uv_idle_stop(idle);
    if (data->ctx) {
        auto &v = data->ctx->closeAsyncPending;
        v.erase(std::remove(v.begin(), v.end(), data), v.end());
    }
    Isolate *isolate = data->isolate;
    HandleScope hs(isolate);
    Local<Function> cb = Local<Function>::New(isolate, data->cb);
    if (!cb.IsEmpty()) {
        v8::TryCatch tryCatch(isolate);
        CallJS(isolate, cb, 0, nullptr);
        if (tryCatch.HasCaught()) {
            reportCaughtJsError(isolate, tryCatch, "closeAsync");
        }
    }
    data->cb.Reset();
    uv_close((uv_handle_t *)idle, [](uv_handle_t *h) {
        CloseAsyncData *d = (CloseAsyncData *)h->data;
        delete d;
    });
}

template<bool SSL>
static void deleteApp(DfwContext *ctx, uWS::TemplatedApp<SSL> *app) {
    unregisterAppContexts(ctx, (void *)app);
    for (auto it = ctx->activeListenSockets.begin(); it != ctx->activeListenSockets.end(); ) {
        if (it->second.app == (void *)app) {
            it = ctx->activeListenSockets.erase(it);
        } else {
            ++it;
        }
    }
    auto it = ctx->appRefs.find((void *)app);
    if (it != ctx->appRefs.end()) {
        it->second->clear();
        delete it->second;
        ctx->appRefs.erase(it);
    }
    if constexpr (SSL) {
        auto &vec = ctx->sslApps;
        vec.erase(std::remove(vec.begin(), vec.end(), (uWS::SSLApp *)app), vec.end());
    } else {
        auto &vec = ctx->apps;
        vec.erase(std::remove(vec.begin(), vec.end(), (uWS::App *)app), vec.end());
    }
    delete app;
}

struct DeferredAppCloseBase {
    uv_idle_t idle;
    DfwContext *ctx;
    virtual ~DeferredAppCloseBase() = default;
    virtual void run() = 0;
};

template<bool SSL>
struct DeferredAppClose : public DeferredAppCloseBase {
    uWS::TemplatedApp<SSL> *app;
    void run() override {
        app->close();
        deleteApp<SSL>(ctx, app);
    }
};

static void deferred_app_close_cb(uv_idle_t *handle) {
    auto *data = (DeferredAppCloseBase *)handle->data;
    uv_idle_stop(handle);
    if (data->ctx) {
        auto &vec = data->ctx->deferredCloses;
        vec.erase(std::remove(vec.begin(), vec.end(), data), vec.end());
    }
    data->run();
    uv_close((uv_handle_t *)handle, [](uv_handle_t *h) {
        delete (DeferredAppCloseBase *)h->data;
    });
}

template<bool SSL>
static void scheduleDeferredAppClose(DfwContext *ctx, uWS::TemplatedApp<SSL> *app) {
    auto refIt = ctx->appRefs.find((void *)app);
    if (refIt != ctx->appRefs.end()) {
        refIt->second->disarmWeak();
    }
    auto *deferred = new DeferredAppClose<SSL>();
    deferred->ctx = ctx;
    deferred->app = app;
    ctx->deferredCloses.push_back(deferred);
    uv_idle_init(ctx->loop, &deferred->idle);
    deferred->idle.data = deferred;
    uv_unref((uv_handle_t *)&deferred->idle);
    uv_idle_start(&deferred->idle, deferred_app_close_cb);
}

template<bool SSL>
static void app_weak_cb(const WeakCallbackInfo<AppRef<SSL>> &data) {
    AppRef<SSL> *ref = data.GetParameter();
    DfwContext *ctx = ref->ctx;
    auto *app = ref->app;
    ctx->appRefs.erase((void *)app);
    delete ref;

    if constexpr (SSL) {
        auto &vec = ctx->sslApps;
        vec.erase(std::remove(vec.begin(), vec.end(), (uWS::SSLApp *)app), vec.end());
    } else {
        auto &vec = ctx->apps;
        vec.erase(std::remove(vec.begin(), vec.end(), (uWS::App *)app), vec.end());
    }

    /* ctx loop is captured at init because weak callbacks may run without a current event loop */
    auto *deferred = new DeferredAppClose<SSL>();
    deferred->ctx = ctx;
    deferred->app = (uWS::TemplatedApp<SSL> *)app;
    ctx->deferredCloses.push_back(deferred);
    uv_idle_init(ctx->loop, &deferred->idle);
    deferred->idle.data = deferred;
    uv_unref((uv_handle_t *)&deferred->idle);
    uv_idle_start(&deferred->idle, deferred_app_close_cb);
}

struct ReqWrapperGuard {
    Local<Object> reqObj;
    ~ReqWrapperGuard() {
        setInternalPointer(reqObj, nullptr);
    }
};

template<bool SSL>
static void app_any(const FunctionCallbackInfo<Value> &args) {
    Isolate *isolate = args.GetIsolate();
    auto *app = (uWS::TemplatedApp<SSL> *)getInternalPointer(args.This());
    if (!app) return;
    if (args.Length() < 2) return;
    NativeString pattern(isolate, args[0]);
    if (pattern.isInvalid(args)) return;
    if (!args[1]->IsFunction()) return;

    UniquePersistent<Function> cb(isolate, Local<Function>::Cast(args[1]));
    DfwContext *ctx = (DfwContext *)External::Cast(*args.Data())->Value();

    app->any(std::string(pattern.getString()), [cb = std::move(cb), ctx](auto *res, auto *req) {
        Isolate *isolate = ctx->isolate;
        v8::HandleScope hs(isolate);

        v8::Local<v8::Object> resObj;
        if constexpr (SSL) {
            resObj = ctx->sslResTemplate.Get(isolate)->Clone();
        } else {
            resObj = ctx->resTemplate.Get(isolate)->Clone();
        }
        setInternalPointer(resObj, res);

        v8::Local<v8::Object> reqObj = ctx->reqTemplate.Get(isolate)->Clone();
        setInternalPointer(reqObj, req);
        ReqWrapperGuard reqGuard{reqObj};

        std::string_view method = req->getCaseSensitiveMethod();
        Local<Value> methodVal;
        if (method == "GET") {
            methodVal = Local<String>::New(isolate, ctx->strMethodGet);
        } else if (method == "POST") {
            methodVal = Local<String>::New(isolate, ctx->strMethodPost);
        } else if (method == "HEAD") {
            methodVal = Local<String>::New(isolate, ctx->strMethodHead);
        } else if (method == "PUT") {
            methodVal = Local<String>::New(isolate, ctx->strMethodPut);
        } else if (method == "DELETE") {
            methodVal = Local<String>::New(isolate, ctx->strMethodDelete);
        } else if (method == "PATCH") {
            methodVal = Local<String>::New(isolate, ctx->strMethodPatch);
        } else if (method == "OPTIONS") {
            methodVal = Local<String>::New(isolate, ctx->strMethodOptions);
        } else {
            methodVal = String::NewFromUtf8(isolate, method.data(), NewStringType::kNormal, method.length()).ToLocalChecked();
        }

        std::string_view url = req->getUrl();
        Local<Value> urlVal;
        if (url.length() <= 128) {
            uint32_t hash = 2166136261u;
            for (unsigned char c : url) {
                hash ^= c;
                hash *= 16777619u;
            }
            auto &entry = ctx->urlCache[hash & 63];
            if (entry.url == url && !entry.val.IsEmpty()) {
                urlVal = entry.val.Get(isolate);
            } else {
                Local<String> s = String::NewFromUtf8(isolate, url.data(), NewStringType::kNormal, url.length()).ToLocalChecked();
                entry.url.assign(url.data(), url.length());
                entry.val.Reset(isolate, s);
                urlVal = s;
            }
        } else {
            urlVal = String::NewFromUtf8(isolate, url.data(), NewStringType::kNormal, url.length()).ToLocalChecked();
        }

        std::string_view query = req->getQuery();
        Local<Value> queryVal;
        if (query.empty()) {
            queryVal = Local<String>::New(isolate, ctx->strEmpty);
        } else {
            queryVal = String::NewFromUtf8(isolate, query.data(), NewStringType::kNormal, query.length()).ToLocalChecked();
        }

        v8::Local<v8::Value> argv[] = {resObj, reqObj, methodVal, urlVal, queryVal};
        v8::TryCatch tryCatch(isolate);
        callJsWithContext(isolate, isolate->GetCurrentContext(), cb.Get(isolate), 5, argv);
        if (tryCatch.HasCaught()) {
            reportCaughtJsError(isolate, tryCatch, "http handler");
            if (getInternalPointer(resObj) == (void *)res) {
                closeUnrespondedHttpResponse<SSL>(res);
            }
        }
    });

    args.GetReturnValue().Set(args.This());
}

template<bool SSL>
static void app_ws(const FunctionCallbackInfo<Value> &args) {
    Isolate *isolate = args.GetIsolate();
    auto *app = (uWS::TemplatedApp<SSL> *)getInternalPointer(args.This());
    if (!app) return;
    DfwContext *ctx = (DfwContext *)External::Cast(*args.Data())->Value();

    NativeString pattern(isolate, args[0]);
    if (pattern.isInvalid(args)) return;

    typename uWS::TemplatedApp<SSL>::template WebSocketBehavior<PerSocketData> behavior = {};

    if (args.Length() >= 2 && args[1]->IsObject()) {
        Local<Object> obj = Local<Object>::Cast(args[1]);
        Local<Context> context = isolate->GetCurrentContext();

        Local<Value> pendingThrow;
        auto getOpt = [&](const char *key) -> Local<Value> {
            v8::TryCatch tryCatch(isolate);
            Local<Value> val;
            if (obj->Get(context, str(isolate, key)).ToLocal(&val)) {
                return val;
            }
            if (tryCatch.HasCaught()) {
                pendingThrow = tryCatch.Exception();
                tryCatch.Reset();
            }
            return Local<Value>();
        };

        auto readNum = [&](const char *key, int32_t &out) -> bool {
            Local<Value> val = getOpt(key);
            if (!pendingThrow.IsEmpty() || val.IsEmpty() || val->IsUndefined()) return false;
            v8::TryCatch tryCatch(isolate);
            if (val->Int32Value(context).To(&out)) return true;
            if (tryCatch.HasCaught()) {
                pendingThrow = tryCatch.Exception();
                tryCatch.Reset();
            } else {
                pendingThrow = v8::Exception::TypeError(str(isolate, "websocket option must be a number"));
            }
            return false;
        };

        auto propagateThrow = [&]() -> bool {
            if (pendingThrow.IsEmpty()) return false;
            args.GetReturnValue().Set(isolate->ThrowException(pendingThrow));
            return true;
        };

        int32_t num = 0;
        if (readNum("maxPayloadLength", num)) {
            if (num < 0) {
                args.GetReturnValue().Set(isolate->ThrowException(v8::Exception::TypeError(str(isolate, "maxPayloadLength must be >= 0"))));
                return;
            }
            behavior.maxPayloadLength = (unsigned int)num;
        }
        if (propagateThrow()) return;
        if (readNum("idleTimeout", num)) {
            if (num != 0 && (num < 8 || num > 960)) {
                args.GetReturnValue().Set(isolate->ThrowException(v8::Exception::TypeError(str(isolate, "idleTimeout must be 0 or between 8 and 960"))));
                return;
            }
            behavior.idleTimeout = (unsigned short)num;
        }
        if (propagateThrow()) return;
        if (readNum("compression", num)) {
            /* vendored ws() reads only the compressor and decompressor parts
             * through those masks and negotiated stream options are derived
             * from their window fields, so any within-mask bit pattern is
             * accepted without reaching a terminate path; bits outside the
             * masks are rejected here instead of being silently truncated */
            const int optionMask = (int)uWS::CompressOptions::_COMPRESSOR_MASK | (int)uWS::CompressOptions::_DECOMPRESSOR_MASK;
            if (num < 0 || (num & ~optionMask) != 0) {
                args.GetReturnValue().Set(isolate->ThrowException(v8::Exception::TypeError(str(isolate, "invalid compression option"))));
                return;
            }
            behavior.compression = (uWS::CompressOptions)num;
        }
        if (propagateThrow()) return;
        if (readNum("maxBackpressure", num)) {
            if (num < 0) {
                args.GetReturnValue().Set(isolate->ThrowException(v8::Exception::TypeError(str(isolate, "maxBackpressure must be >= 0"))));
                return;
            }
            behavior.maxBackpressure = (unsigned int)num;
        }
        if (propagateThrow()) return;
        if (readNum("closeOnBackpressureLimit", num)) behavior.closeOnBackpressureLimit = num;
        if (propagateThrow()) return;
        if (readNum("sendPingsAutomatically", num)) behavior.sendPingsAutomatically = num;
        if (propagateThrow()) return;
        if (readNum("maxLifetime", num)) behavior.maxLifetime = std::max(0, std::min<int>(num, 239));
        if (propagateThrow()) return;

        UniquePersistent<Function> upgradePf, openPf, messagePf, drainPf, closePf;
        Local<Value> v;
        v = getOpt("upgrade");
        if (propagateThrow()) return;
        if (!v.IsEmpty() && v->IsFunction()) upgradePf.Reset(isolate, Local<Function>::Cast(v));
        v = getOpt("open");
        if (propagateThrow()) return;
        if (!v.IsEmpty() && v->IsFunction()) openPf.Reset(isolate, Local<Function>::Cast(v));
        v = getOpt("message");
        if (propagateThrow()) return;
        if (!v.IsEmpty() && v->IsFunction()) messagePf.Reset(isolate, Local<Function>::Cast(v));
        v = getOpt("drain");
        if (propagateThrow()) return;
        if (!v.IsEmpty() && v->IsFunction()) drainPf.Reset(isolate, Local<Function>::Cast(v));
        v = getOpt("close");
        if (propagateThrow()) return;
        if (!v.IsEmpty() && v->IsFunction()) closePf.Reset(isolate, Local<Function>::Cast(v));

        if (!upgradePf.IsEmpty()) {
            behavior.upgrade = [upgradePf = std::move(upgradePf), ctx](auto *res, auto *req, auto *context) {
                Isolate *isolate = ctx->isolate;
                HandleScope hs(isolate);
                Local<Object> resObj;
                if constexpr (SSL) {
                    resObj = ctx->sslResTemplate.Get(isolate)->Clone();
                } else {
                    resObj = ctx->resTemplate.Get(isolate)->Clone();
                }
                setInternalPointer(resObj, res);
                Local<Object> reqObj = ctx->reqTemplate.Get(isolate)->Clone();
                setInternalPointer(reqObj, req);
                Local<Value> argv[3] = {resObj, reqObj, External::New(isolate, (void *)context)};
                v8::TryCatch tryCatch(isolate);
                CallJS(isolate, Local<Function>::New(isolate, upgradePf), 3, argv);
                if (tryCatch.HasCaught()) {
                    reportCaughtJsError(isolate, tryCatch, "websocket upgrade");
                    if (getInternalPointer(resObj) == (void *)res) {
                        closeUnrespondedHttpResponse<SSL>(res);
                    }
                }
                setInternalPointer(reqObj, nullptr);
            };
        }

        behavior.open = [openPf = std::move(openPf), ctx](auto *ws) {
            Isolate *isolate = ctx->isolate;
            HandleScope hs(isolate);
            Local<Object> wsObj = (SSL ? ctx->sslWsTemplate : ctx->wsTemplate).Get(isolate)->Clone();
            setInternalPointer(wsObj, ws);
            PerSocketData *psd = (PerSocketData *)ws->getUserData();
            if (!psd->socketPf.IsEmpty()) {
                TryCatch tryCatch(isolate);
                Local<Context> context = isolate->GetCurrentContext();
                Local<Object> userData = Local<Object>::New(isolate, psd->socketPf);
                Local<Array> keys;
                if (userData->GetOwnPropertyNames(context).ToLocal(&keys)) {
                    for (uint32_t i = 0; i < keys->Length(); i++) {
                        Local<Value> key;
                        if (!keys->Get(context, i).ToLocal(&key)) continue;
                        Local<Value> val;
                        if (!userData->Get(context, key).ToLocal(&val)) {
                            if (tryCatch.HasCaught()) break;
                            continue;
                        }
                        Maybe<bool> setRes = wsObj->Set(context, key, val);
                        (void)setRes;
                        if (tryCatch.HasCaught()) break;
                    }
                }
                if (!tryCatch.HasCaught()) {
                    Local<Array> syms;
                    if (userData->GetOwnPropertyNames(context, static_cast<PropertyFilter>(SKIP_STRINGS)).ToLocal(&syms)) {
                        for (uint32_t i = 0; i < syms->Length(); i++) {
                            Local<Value> sym;
                            if (!syms->Get(context, i).ToLocal(&sym)) continue;
                            Local<Value> val;
                            if (!userData->Get(context, sym).ToLocal(&val)) {
                                if (tryCatch.HasCaught()) break;
                                continue;
                            }
                            Maybe<bool> setRes = wsObj->Set(context, sym, val);
                            (void)setRes;
                            if (tryCatch.HasCaught()) break;
                        }
                    }
                }
                if (tryCatch.HasCaught()) {
                    reportCaughtJsError(isolate, tryCatch, "websocket userData copy");
                }
            }
            psd->socketPf.Reset(isolate, wsObj);
            if (!openPf.IsEmpty()) {
                Local<Value> argv[] = {wsObj};
                v8::TryCatch tryCatch(isolate);
                CallJS(isolate, Local<Function>::New(isolate, openPf), 1, argv);
                if (tryCatch.HasCaught()) {
                    reportCaughtJsError(isolate, tryCatch, "websocket open");
                    if (getInternalPointer(wsObj) == (void *)ws) {
                        ws->close();
                    }
                }
            }
        };

        if (!messagePf.IsEmpty()) {
            behavior.message = [messagePf = std::move(messagePf), isolate](auto *ws, std::string_view msg, uWS::OpCode op) {
                HandleScope hs(isolate);
                Local<ArrayBuffer> ab = ArrayBuffer_New(isolate, (void *)msg.data(), msg.length());
                PerSocketData *psd = (PerSocketData *)ws->getUserData();
                Local<Object> wsObj = Local<Object>::New(isolate, psd->socketPf);
                Local<Value> argv[3] = {wsObj, ab, Boolean::New(isolate, op == uWS::OpCode::BINARY)};
                v8::TryCatch tryCatch(isolate);
                CallJS(isolate, Local<Function>::New(isolate, messagePf), 3, argv);
                if (tryCatch.HasCaught()) {
                    reportCaughtJsError(isolate, tryCatch, "websocket message");
                    if (!wsObj.IsEmpty() && getInternalPointer(wsObj) == (void *)ws) {
                        ws->close();
                    }
                }
                ab->Detach();
            };
        }

        if (!drainPf.IsEmpty()) {
            behavior.drain = [drainPf = std::move(drainPf), isolate](auto *ws) {
                HandleScope hs(isolate);
                PerSocketData *psd = (PerSocketData *)ws->getUserData();
                Local<Object> wsObj = Local<Object>::New(isolate, psd->socketPf);
                Local<Value> argv[1] = {wsObj};
                v8::TryCatch tryCatch(isolate);
                CallJS(isolate, Local<Function>::New(isolate, drainPf), 1, argv);
                if (tryCatch.HasCaught()) {
                    reportCaughtJsError(isolate, tryCatch, "websocket drain");
                    if (!wsObj.IsEmpty() && getInternalPointer(wsObj) == (void *)ws) {
                        ws->close();
                    }
                }
            };
        }

        behavior.close = [closePf = std::move(closePf), isolate](auto *ws, int code, std::string_view msg) {
            HandleScope hs(isolate);
            Local<ArrayBuffer> ab = ArrayBuffer_New(isolate, (void *)msg.data(), msg.length());
            PerSocketData *psd = (PerSocketData *)ws->getUserData();
            if (psd && !psd->socketPf.IsEmpty()) {
                Local<Object> wsObj = Local<Object>::New(isolate, psd->socketPf);
                if (wsObj->InternalFieldCount() > 0) {
                    setInternalPointer(wsObj, nullptr);
                }
                if (!closePf.IsEmpty()) {
                    Local<Value> argv[3] = {wsObj, Integer::New(isolate, code), ab};
                    v8::TryCatch tryCatch(isolate);
                    CallJS(isolate, Local<Function>::New(isolate, closePf), 3, argv);
                    if (tryCatch.HasCaught()) {
                        reportCaughtJsError(isolate, tryCatch, "websocket close");
                    }
                }
                psd->socketPf.Reset();
            }
            ab->Detach();
        };
    }

    app->template ws<PerSocketData>(std::string(pattern.getString()), std::move(behavior));
    registerWsContext(ctx, (void *)app, app->getHttpContextHandle(), app->getLastWebSocketContext());
    args.GetReturnValue().Set(args.This());
}

template<bool SSL>
static void app_listen(const FunctionCallbackInfo<Value> &args) {
    Isolate *isolate = args.GetIsolate();
    auto *app = (uWS::TemplatedApp<SSL> *)getInternalPointer(args.This());
    if (!app) return;
    DfwContext *ctx = (DfwContext *)External::Cast(*args.Data())->Value();

    UniquePersistent<Function> cbPf;
    if (args.Length() > 0 && args[args.Length() - 1]->IsFunction()) {
        cbPf.Reset(isolate, Local<Function>::Cast(args[args.Length() - 1]));
    }

    auto cb = [cbPf = std::move(cbPf), isolate, ctx, app](auto *token) mutable {
        if (token) {
            ctx->activeListenSockets[(void *)token] = {(void *)app, SSL};
        }
        if (cbPf.IsEmpty()) return;
        HandleScope hs(isolate);
        Local<Value> argv[] = {token ? Local<Value>::Cast(External::New(isolate, token)) : Local<Value>::Cast(Boolean::New(isolate, false))};
        Local<Function> fn = Local<Function>::New(isolate, cbPf);
        v8::TryCatch tryCatch(isolate);
        CallJS(isolate, fn, 1, argv);
        if (tryCatch.HasCaught()) {
            reportCaughtJsError(isolate, tryCatch, "listen");
        }
        cbPf.Reset();
    };

    std::string host;
    if (args.Length() > 0 && args[0]->IsString()) {
        NativeString h(isolate, args[0]);
        if (h.isInvalid(args)) return;
        host = h.getString();
    }

    std::vector<int> nums;
    int endIdx = cbPf.IsEmpty() ? args.Length() : args.Length() - 1;
    int startIdx = (args.Length() > 0 && args[0]->IsNumber()) ? 0 : 1;
    for (int i = startIdx; i < endIdx; i++) {
        uint32_t val = 0;
        if (args[i]->Uint32Value(isolate->GetCurrentContext()).To(&val)) {
            nums.push_back(val);
        }
    }

    app->listen(host, nums.size() ? nums[0] : 0, nums.size() > 1 ? nums[1] : 0, std::move(cb));
    args.GetReturnValue().Set(args.This());
}

template<bool SSL>
static void app_close(const FunctionCallbackInfo<Value> &args) {
    auto *app = (uWS::TemplatedApp<SSL> *)getInternalPointer(args.This());
    if (!app) return;
    DfwContext *ctx = (DfwContext *)External::Cast(*args.Data())->Value();
    setInternalPointer(args.This(), nullptr);
    scheduleDeferredAppClose<SSL>(ctx, app);
    args.GetReturnValue().Set(args.This());
}

static void scheduleCloseAsyncCallback(Isolate *isolate, DfwContext *ctx, Local<Function> fn) {
    UniquePersistent<Function> cbP(isolate, fn);

    CloseAsyncData *data = new CloseAsyncData;
    data->isolate = isolate;
    data->cb = std::move(cbP);
    data->ctx = ctx;
    if (ctx) ctx->closeAsyncPending.push_back(data);

    uv_idle_init(ctx->loop, &data->idle);
    data->idle.data = data;
    uv_idle_start(&data->idle, close_async_cb);
}

template<bool SSL>
static void app_close_async(const FunctionCallbackInfo<Value> &args) {
    Isolate *isolate = args.GetIsolate();
    DfwContext *ctx = (DfwContext *)External::Cast(*args.Data())->Value();
    auto *app = (uWS::TemplatedApp<SSL> *)getInternalPointer(args.This());
    if (!app) {
        /* already closed: the callback must still fire instead of hanging */
        if (args.Length() > 0 && args[0]->IsFunction()) {
            scheduleCloseAsyncCallback(isolate, ctx, Local<Function>::Cast(args[0]));
        }
        args.GetReturnValue().Set(args.This());
        return;
    }
    setInternalPointer(args.This(), nullptr);
    scheduleDeferredAppClose<SSL>(ctx, app);

    if (args.Length() > 0 && args[0]->IsFunction()) {
        scheduleCloseAsyncCallback(isolate, ctx, Local<Function>::Cast(args[0]));
    }

    args.GetReturnValue().Set(args.This());
}

enum TlsFileState { TlsFileMissing, TlsFileEmpty, TlsFilePresent };

static TlsFileState tlsFileState(const std::string &path) {
    FILE *fp = fopen(path.c_str(), "rb");
    if (!fp) return TlsFileMissing;
    int first = fgetc(fp);
    fclose(fp);
    return first == EOF ? TlsFileEmpty : TlsFilePresent;
}

static int tlsPassphraseCb(char *buf, int size, int, void *userData) {
    const char *passphrase = (const char *)userData;
    if (!passphrase) return 0;
    size_t length = strlen(passphrase);
    if (length >= (size_t)size) return -1;
    memcpy(buf, passphrase, length);
    return (int)length;
}

static X509 *tlsLoadCert(const std::string &path) {
    BIO *bio = BIO_new_file(path.c_str(), "r");
    if (!bio) return nullptr;
    X509 *cert = PEM_read_bio_X509(bio, nullptr, nullptr, nullptr);
    BIO_free(bio);
    if (!cert) ERR_clear_error();
    return cert;
}

static EVP_PKEY *tlsLoadKey(const std::string &path, const std::string &passphrase) {
    BIO *bio = BIO_new_file(path.c_str(), "r");
    if (!bio) return nullptr;
    EVP_PKEY *key = PEM_read_bio_PrivateKey(bio, nullptr, tlsPassphraseCb, (void *)passphrase.c_str());
    BIO_free(bio);
    if (!key) ERR_clear_error();
    return key;
}

static bool tlsCertLoadable(const std::string &path) {
    X509 *cert = tlsLoadCert(path);
    if (!cert) return false;
    X509_free(cert);
    return true;
}

static bool tlsKeyLoadable(const std::string &path, const std::string &passphrase) {
    EVP_PKEY *key = tlsLoadKey(path, passphrase);
    if (!key) return false;
    EVP_PKEY_free(key);
    return true;
}

static bool tlsCaChainLoadable(const std::string &path) {
    BIO *bio = BIO_new_file(path.c_str(), "r");
    if (!bio) return false;
    int count = 0;
    while (true) {
        X509 *cert = PEM_read_bio_X509(bio, nullptr, nullptr, nullptr);
        if (!cert) break;
        X509_free(cert);
        count++;
    }
    BIO_free(bio);
    ERR_clear_error();
    return count >= 1;
}

/* 1 when the key matches the cert, 0 on mismatch, -1 when either fails to load */
static int tlsPairMatches(const std::string &certPath, const std::string &keyPath, const std::string &passphrase) {
    X509 *cert = tlsLoadCert(certPath);
    EVP_PKEY *key = tlsLoadKey(keyPath, passphrase);
    if (!cert || !key) {
        if (cert) X509_free(cert);
        if (key) EVP_PKEY_free(key);
        return -1;
    }
    int matches = X509_check_private_key(cert, key);
    X509_free(cert);
    EVP_PKEY_free(key);
    if (matches != 1) ERR_clear_error();
    return matches == 1 ? 1 : 0;
}

static void app_add_server_name(const FunctionCallbackInfo<Value> &args) {
    Isolate *isolate = args.GetIsolate();
    auto *app = (uWS::SSLApp *)getInternalPointer(args.This());
    if (!app) return;
    if (args.Length() == 0) return;
    Local<Context> context = isolate->GetCurrentContext();

    NativeString hostname(isolate, args[0]);
    if (hostname.isInvalid(args)) return;

    uWS::SocketContextOptions opts = {};
    std::string keyFile, certFile, caFile, passphrase, ciphers;

    if (args.Length() >= 2 && args[1]->IsObject()) {
        Local<Object> optsObj = Local<Object>::Cast(args[1]);

        auto getStr = [&](const char *name, std::string &out) {
            Local<Value> v;
            if (optsObj->Get(context, str(isolate, name)).ToLocal(&v) && !v.IsEmpty() && !v->IsUndefined() && !v->IsNull()) {
                String::Utf8Value utf(isolate, v);
                out = std::string(*utf, utf.length());
            }
        };

        getStr("key_file_name", keyFile);
        getStr("cert_file_name", certFile);
        getStr("ca_file_name", caFile);
        getStr("passphrase", passphrase);
        getStr("ssl_ciphers", ciphers);

        if (keyFile.length()) opts.key_file_name = keyFile.c_str();
        if (certFile.length()) opts.cert_file_name = certFile.c_str();
        if (caFile.length()) opts.ca_file_name = caFile.c_str();
        if (passphrase.length()) opts.passphrase = passphrase.c_str();
        if (ciphers.length()) opts.ssl_ciphers = ciphers.c_str();
    }

    {
        std::string hostName(hostname.getString());
        auto failWith = [&](const std::string &message) {
            args.GetReturnValue().Set(isolate->ThrowException(v8::Exception::Error(str(isolate, message.c_str()))));
        };
        auto failOnFileState = [&](const char *role, const std::string &file) -> bool {
            if (file.empty()) return false;
            TlsFileState state = tlsFileState(file);
            if (state == TlsFileMissing) {
                failWith("addServerName \"" + hostName + "\": " + role + " file not found: " + file);
                return true;
            }
            if (state == TlsFileEmpty) {
                failWith("addServerName \"" + hostName + "\": " + role + " file is empty: " + file);
                return true;
            }
            return false;
        };
        if (failOnFileState("key", keyFile) || failOnFileState("cert", certFile) || failOnFileState("ca", caFile)) {
            return;
        }
        if (!certFile.empty() && !tlsCertLoadable(certFile)) {
            failWith("addServerName \"" + hostName + "\": cert file is not a loadable x509 certificate: " + certFile);
            return;
        }
        if (!caFile.empty() && !tlsCaChainLoadable(caFile)) {
            failWith("addServerName \"" + hostName + "\": ca file contains no loadable x509 certificates: " + caFile);
            return;
        }
        if (!keyFile.empty() && !tlsKeyLoadable(keyFile, passphrase)) {
            failWith("addServerName \"" + hostName + "\": key file is not a loadable private key: " + keyFile);
            return;
        }
        if (!certFile.empty() && !keyFile.empty()) {
            int pair = tlsPairMatches(certFile, keyFile, passphrase);
            if (pair == 0) {
                failWith("addServerName \"" + hostName + "\": cert and key files do not match: cert=" + certFile + " key=" + keyFile);
                return;
            }
            if (pair < 0) {
                failWith("addServerName \"" + hostName + "\": cert and key files could not be loaded for matching: cert=" + certFile + " key=" + keyFile);
                return;
            }
        }
    }

    /* the vendored addServerName returns no failure signal, so surface any
     * openssl error it queued while building the per-name context */
    ERR_clear_error();
    app->addServerName(std::string(hostname.getString()), opts);
    {
        unsigned long opensslError = ERR_get_error();
        if (opensslError) {
            char errorBuf[256] = {};
            ERR_error_string_n(opensslError, errorBuf, sizeof(errorBuf));
            ERR_clear_error();
            std::string hostName(hostname.getString());
            args.GetReturnValue().Set(isolate->ThrowException(v8::Exception::Error(str(isolate, ("addServerName \"" + hostName + "\": " + errorBuf).c_str()))));
            return;
        }
    }
    args.GetReturnValue().Set(args.This());
}

static void app_ssl_constructor(const FunctionCallbackInfo<Value> &args) {
    Isolate *isolate = args.GetIsolate();
    DfwContext *ctx = (DfwContext *)External::Cast(*args.Data())->Value();
    Local<Context> context = isolate->GetCurrentContext();

    uWS::SocketContextOptions sslOpts = {};
    std::string keyFile, certFile, caFile, passphrase, ciphers;

    if (args.Length() >= 1 && args[0]->IsObject()) {
        Local<Object> opts = Local<Object>::Cast(args[0]);

        auto getStr = [&](const char *name, std::string &out) {
            Local<Value> v;
            if (opts->Get(context, str(isolate, name)).ToLocal(&v) && !v.IsEmpty() && !v->IsUndefined() && !v->IsNull()) {
                String::Utf8Value utf(isolate, v);
                out = std::string(*utf, utf.length());
            }
        };

        getStr("key_file_name", keyFile);
        getStr("cert_file_name", certFile);
        getStr("ca_file_name", caFile);
        getStr("passphrase", passphrase);
        getStr("ssl_ciphers", ciphers);

        if (keyFile.length()) sslOpts.key_file_name = keyFile.c_str();
        if (certFile.length()) sslOpts.cert_file_name = certFile.c_str();
        if (caFile.length()) sslOpts.ca_file_name = caFile.c_str();
        if (passphrase.length()) sslOpts.passphrase = passphrase.c_str();
        if (ciphers.length()) sslOpts.ssl_ciphers = ciphers.c_str();
    }

    uWS::SSLApp *app = new uWS::SSLApp(sslOpts);
    if (app->constructorFailed()) {
        delete app;
        char errorBuf[256] = {};
        unsigned long opensslError = ERR_get_error();
        std::string message = "ssl app construction failed (check cert/key paths)";
        if (opensslError) {
            ERR_error_string_n(opensslError, errorBuf, sizeof(errorBuf));
            if (errorBuf[0]) message = std::string("ssl app construction failed: ") + errorBuf;
        }
        ERR_clear_error();
        args.GetReturnValue().Set(isolate->ThrowException(
            v8::Exception::Error(str(isolate, message.c_str()))
        ));
        return;
    }
    ctx->sslApps.push_back(app);

    Local<FunctionTemplate> tpl;
    if (ctx->sslAppTemplate.IsEmpty()) {
        tpl = FunctionTemplate::New(isolate);
        tpl->InstanceTemplate()->SetInternalFieldCount(1);
        Local<External> ext = External::New(isolate, ctx);
        auto pt = tpl->PrototypeTemplate();
        pt->Set(str(isolate, "any"), FunctionTemplate::New(isolate, app_any<true>, ext));
        pt->Set(str(isolate, "ws"), FunctionTemplate::New(isolate, app_ws<true>, ext));
        pt->Set(str(isolate, "listen"), FunctionTemplate::New(isolate, app_listen<true>, ext));
        pt->Set(str(isolate, "close"), FunctionTemplate::New(isolate, app_close<true>, ext));
        pt->Set(str(isolate, "closeAsync"), FunctionTemplate::New(isolate, app_close_async<true>, ext));
        pt->Set(str(isolate, "addServerName"), FunctionTemplate::New(isolate, app_add_server_name, ext));
        ctx->sslAppTemplate.Reset(isolate, tpl);
    } else {
        tpl = Local<FunctionTemplate>::New(isolate, ctx->sslAppTemplate);
    }

    Local<Object> appObj = tpl->GetFunction(context).ToLocalChecked()->NewInstance(context).ToLocalChecked();
    setInternalPointer(appObj, app);

    AppRef<true> *ref = new AppRef<true>;
    ref->ctx = ctx;
    ref->app = app;
    ref->persistent.Reset(isolate, appObj);
    ref->persistent.SetWeak(ref, app_weak_cb<true>, WeakCallbackType::kParameter);
    ctx->appRefs[(void *)app] = ref;

    args.GetReturnValue().Set(appObj);
}

static void app_constructor(const FunctionCallbackInfo<Value> &args) {
    Isolate *isolate = args.GetIsolate();
    DfwContext *ctx = (DfwContext *)External::Cast(*args.Data())->Value();

    uWS::App *app = new uWS::App();
    if (app->constructorFailed()) {
        delete app;
        args.GetReturnValue().Set(isolate->ThrowException(v8::Exception::Error(str(isolate, "app construction failed"))));
        return;
    }
    ctx->apps.push_back(app);

    Local<FunctionTemplate> tpl;
    if (ctx->appTemplate.IsEmpty()) {
        tpl = FunctionTemplate::New(isolate);
        tpl->InstanceTemplate()->SetInternalFieldCount(1);
        Local<External> ext = External::New(isolate, ctx);
        auto pt = tpl->PrototypeTemplate();
        pt->Set(str(isolate, "any"), FunctionTemplate::New(isolate, app_any<false>, ext));
        pt->Set(str(isolate, "ws"), FunctionTemplate::New(isolate, app_ws<false>, ext));
        pt->Set(str(isolate, "listen"), FunctionTemplate::New(isolate, app_listen<false>, ext));
        pt->Set(str(isolate, "close"), FunctionTemplate::New(isolate, app_close<false>, ext));
        pt->Set(str(isolate, "closeAsync"), FunctionTemplate::New(isolate, app_close_async<false>, ext));
        ctx->appTemplate.Reset(isolate, tpl);
    } else {
        tpl = Local<FunctionTemplate>::New(isolate, ctx->appTemplate);
    }

    Local<Object> appObj = tpl->GetFunction(isolate->GetCurrentContext()).ToLocalChecked()->NewInstance(isolate->GetCurrentContext()).ToLocalChecked();
    setInternalPointer(appObj, app);

    AppRef<false> *ref = new AppRef<false>;
    ref->ctx = ctx;
    ref->app = app;
    ref->persistent.Reset(isolate, appObj);
    ref->persistent.SetWeak(ref, app_weak_cb<false>, WeakCallbackType::kParameter);
    ctx->appRefs[(void *)app] = ref;

    args.GetReturnValue().Set(appObj);
}

static void us_listen_socket_close_fn(const FunctionCallbackInfo<Value> &args) {
    if (args.Length() == 0 || !args[0]->IsExternal()) return;
    DfwContext *ctx = (DfwContext *)External::Cast(*args.Data())->Value();
    void *ptr = External::Cast(*args[0])->Value();
    auto it = ctx->activeListenSockets.find(ptr);
    if (it == ctx->activeListenSockets.end()) return;
    int isSSL = it->second.isSSL ? 1 : 0;
    ctx->activeListenSockets.erase(it);
    us_listen_socket_close(isSSL, (struct us_listen_socket_t *)ptr);
}

static void us_socket_local_port_fn(const FunctionCallbackInfo<Value> &args) {
    if (args.Length() == 0 || !args[0]->IsExternal()) {
        args.GetReturnValue().Set(Integer::New(args.GetIsolate(), -1));
        return;
    }
    DfwContext *ctx = (DfwContext *)External::Cast(*args.Data())->Value();
    void *ptr = External::Cast(*args[0])->Value();
    auto it = ctx->activeListenSockets.find(ptr);
    if (it == ctx->activeListenSockets.end()) {
        args.GetReturnValue().Set(Integer::New(args.GetIsolate(), -1));
        return;
    }
    int port = us_socket_local_port(it->second.isSSL ? 1 : 0, (struct us_socket_t *)ptr);
    args.GetReturnValue().Set(Integer::New(args.GetIsolate(), port));
}

extern "C" NODE_MODULE_EXPORT void
NODE_MODULE_INITIALIZER(Local<Object> exports, Local<Value> module, Local<Context> context) {
    Isolate *isolate = Isolate::GetCurrent();
    uv_loop_t *loop = node::GetCurrentEventLoop(isolate);
    uWS::Loop::get(loop);

    DfwContext *ctx = new DfwContext;
    ctx->isolate = isolate;
    ctx->loop = loop;
    ctx->strMethodGet.Reset(isolate, str(isolate, "GET"));
    ctx->strMethodPost.Reset(isolate, str(isolate, "POST"));
    ctx->strMethodHead.Reset(isolate, str(isolate, "HEAD"));
    ctx->strMethodPut.Reset(isolate, str(isolate, "PUT"));
    ctx->strMethodDelete.Reset(isolate, str(isolate, "DELETE"));
    ctx->strMethodPatch.Reset(isolate, str(isolate, "PATCH"));
    ctx->strMethodOptions.Reset(isolate, str(isolate, "OPTIONS"));
    ctx->strEmpty.Reset(isolate, String::Empty(isolate));
    ctx->strJsonCt.Reset(isolate, str(isolate, "application/json"));
    ctx->strHtmlCt.Reset(isolate, str(isolate, "text/html; charset=utf-8"));
    ctx->strTextCt.Reset(isolate, str(isolate, "text/plain; charset=utf-8"));

    Local<External> ext = External::New(isolate, ctx);

    ctx->resTemplate.Reset(isolate, createResTemplate<false>(isolate, ext));
    ctx->sslResTemplate.Reset(isolate, createResTemplate<true>(isolate, ext));
    Local<Object> reqTpl = createReqTemplate(isolate);
    ctx->reqTemplate.Reset(isolate, reqTpl);
    ctx->wsTemplate.Reset(isolate, WebSocketWrapper::init<0>(isolate));
    ctx->sslWsTemplate.Reset(isolate, WebSocketWrapper::init<1>(isolate));

    exports->Set(context, str(isolate, "App"),
        FunctionTemplate::New(isolate, app_constructor, ext)->GetFunction(context).ToLocalChecked()).ToChecked();

    exports->Set(context, str(isolate, "SSLApp"),
        FunctionTemplate::New(isolate, app_ssl_constructor, ext)->GetFunction(context).ToLocalChecked()).ToChecked();

    exports->Set(context, str(isolate, "us_listen_socket_close"),
        FunctionTemplate::New(isolate, us_listen_socket_close_fn, ext)->GetFunction(context).ToLocalChecked()).ToChecked();

    exports->Set(context, str(isolate, "us_socket_local_port"),
        FunctionTemplate::New(isolate, us_socket_local_port_fn, ext)->GetFunction(context).ToLocalChecked()).ToChecked();

    exports->Set(context, str(isolate, "DISABLED"),
        Integer::NewFromUnsigned(isolate, uWS::DISABLED)).ToChecked();
    exports->Set(context, str(isolate, "SHARED_COMPRESSOR"),
        Integer::NewFromUnsigned(isolate, uWS::SHARED_COMPRESSOR)).ToChecked();

    exports->Set(context, str(isolate, "version"), str(isolate, DFWS_VERSION)).ToChecked();

    node::AddEnvironmentCleanupHook(isolate, [](void *arg) {
        DfwContext *ctx = (DfwContext *)arg;
        for (auto *cad : ctx->closeAsyncPending) {
            uv_idle_stop(&cad->idle);
            cad->cb.Reset();
            if (!uv_is_closing((uv_handle_t *)&cad->idle)) {
                uv_close((uv_handle_t *)&cad->idle, [](uv_handle_t *h) {
                    delete (CloseAsyncData *)h->data;
                });
            }
        }
        ctx->closeAsyncPending.clear();

        for (auto *dc : ctx->deferredCloses) {
            uv_idle_stop(&dc->idle);
            dc->run();
            if (!uv_is_closing((uv_handle_t *)&dc->idle)) {
                uv_close((uv_handle_t *)&dc->idle, [](uv_handle_t *h) {
                    delete (DeferredAppCloseBase *)h->data;
                });
            }
        }
        ctx->deferredCloses.clear();

        for (auto &pair : ctx->appRefs) {
            pair.second->clear();
            delete pair.second;
        }
        ctx->appRefs.clear();
        ctx->activeListenSockets.clear();
        for (auto *app : ctx->apps) {
            app->close();
            delete app;
        }
        for (auto *app : ctx->sslApps) {
            app->close();
            delete app;
        }
        ctx->apps.clear();
        ctx->sslApps.clear();
        ctx->strMethodGet.Reset();
        ctx->strMethodPost.Reset();
        ctx->strMethodHead.Reset();
        ctx->strMethodPut.Reset();
        ctx->strMethodDelete.Reset();
        ctx->strMethodPatch.Reset();
        ctx->strMethodOptions.Reset();
        ctx->strEmpty.Reset();
        ctx->strJsonCt.Reset();
        ctx->strHtmlCt.Reset();
        ctx->strTextCt.Reset();
        for (auto &entry : ctx->urlCache) {
            entry.val.Reset();
            entry.url.clear();
        }
        ctx->wsContextOwners.clear();
        ctx->httpContextOwners.clear();
        ctx->reqTemplate.Reset();
        ctx->resTemplate.Reset();
        ctx->sslResTemplate.Reset();
        ctx->appTemplate.Reset();
        ctx->sslAppTemplate.Reset();
        uWS::Loop::get()->free();
        delete ctx;
    }, ctx);
}