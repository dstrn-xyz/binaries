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

#ifndef ADDON_UTILITIES_H
#define ADDON_UTILITIES_H

#include "App.h"
#include "BloomFilter.h"
#include <string>
#include <string_view>
#include <chrono>
#include <cstdint>
#include <memory>
#include <vector>
#include <functional>
#include <utility>

#ifndef DFW_NO_SSL
    #include <openssl/ssl.h>
    #include <openssl/x509.h>
#endif

#include <v8.h>
#include <v8-fast-api-calls.h>
#include <node_version.h>
using namespace v8;

void *getInternalPointer(const Local<Object> &holder) {
    #if (NODE_MODULE_VERSION >= 147)
        return holder->GetAlignedPointerFromInternalField(0, kEmbedderDataTypeTagDefault);
    #else
        return holder->GetAlignedPointerFromInternalField(0);
    #endif
}

void setInternalPointer(const Local<Object> &holder, void *value) {
    #if (NODE_MODULE_VERSION >= 147)
        holder->SetAlignedPointerInInternalField(0, value, kEmbedderDataTypeTagDefault);
    #else
        holder->SetAlignedPointerInInternalField(0, value);
    #endif
}

#include <node.h>

MaybeLocal<Value> CallJS(Isolate *isolate, Local<Function> f, int argc, Local<Value> *argv) {
    v8::MicrotasksScope microtasksScope(isolate->GetCurrentContext(), v8::MicrotasksScope::kRunMicrotasks);
    return f->Call(isolate->GetCurrentContext(), isolate->GetCurrentContext()->Global(), argc, argv);
}

Local<v8::ArrayBuffer> ArrayBuffer_New(Isolate *isolate, void *data, size_t length) {
    std::unique_ptr<BackingStore> backingStore = ArrayBuffer::NewBackingStore(data, length, [](void* data, size_t length, void* deleter_data) {}, nullptr);
    return ArrayBuffer::New(isolate, std::shared_ptr<BackingStore>(backingStore.release()));
}

Local<v8::ArrayBuffer> ArrayBuffer_NewCopy(Isolate *isolate, void *data, size_t length) {
    Local<ArrayBuffer> ab = ArrayBuffer::New(isolate, length);
    memcpy(ab->GetBackingStore()->Data(), data, length);
    return ab;
}

struct PerSocketData {
    UniquePersistent<Object> socketPf;
};

namespace uWS { template <bool SSL> struct TemplatedApp; typedef TemplatedApp<false> App; typedef TemplatedApp<true> SSLApp; struct H3App; }

static inline bool missingArguments(int length, const FunctionCallbackInfo<Value> &args) {
    if (args.Length() < length) {
        std::string message = "Function requires at least ";
        message += std::to_string(length);
        message += " arguments.";
        args.GetReturnValue().Set(args.GetIsolate()->ThrowException(v8::Exception::Error(String::NewFromUtf8(args.GetIsolate(), message.c_str(), NewStringType::kNormal).ToLocalChecked())));
        return true;
    }
    return false;
}

template <bool AllowStringView = false>
class NativeString {
    char *data;
    size_t length;
    size_t allocated_size = 0;
    bool allocated = false;
    bool invalid = false;

    inline static thread_local std::vector<char> pool = std::vector<char>(128 * 1024);
    inline static thread_local size_t pool_offset = 0;
    inline static thread_local int ref_count = 0;

    static char* alloc(size_t &size) {
        size = (size + 7) & ~7;
        if (pool_offset + size > pool.size()) {
            return (char*)std::malloc(size);
        }

        char* ptr = pool.data() + pool_offset;
        pool_offset += size;
        return ptr;
    }

    static void free(char* ptr, size_t size) {
        if (ptr < pool.data() || ptr >= pool.data() + pool.size()) {
            ::free(ptr);
        } else if (ptr + size == pool.data() + pool_offset) {
            pool_offset -= size;
        }
    }

public:
    NativeString(Isolate *isolate, const Local<Value> &value) {
        if (ref_count == 0) {
            pool_offset = 0;
        }
        ref_count++;

        if (value->IsUndefined()) {
            data = nullptr;
            length = 0;
        } else if (value->IsString()) {
            Local<String> string = Local<String>::Cast(value);

            #if (V8_MAJOR_VERSION >= 13)
                length = string->Utf8LengthV2(isolate);
                allocated_size = length;
                data = alloc(allocated_size);
                if (!data) {
                    invalid = true;
                    return;
                }
                allocated = true;
                string->WriteUtf8V2(isolate, data, length);
            #else
                length = string->Utf8Length(isolate);
                allocated_size = length;
                data = alloc(allocated_size);
                if (!data) {
                    invalid = true;
                    return;
                }
                allocated = true;
                string->WriteUtf8(isolate, data, length, nullptr, String::WriteOptions::NO_NULL_TERMINATION);
            #endif

        } else if (value->IsArrayBufferView()) {
            Local<ArrayBufferView> arrayBufferView = Local<ArrayBufferView>::Cast(value);
            auto contents = arrayBufferView->Buffer()->GetBackingStore();
            length = arrayBufferView->ByteLength();
            data = (char *) contents->Data() + arrayBufferView->ByteOffset();
        } else if (value->IsArrayBuffer()) {
            Local<ArrayBuffer> arrayBuffer = Local<ArrayBuffer>::Cast(value);
            auto contents = arrayBuffer->GetBackingStore();
            length = contents->ByteLength();
            data = (char *) contents->Data();
        } else if (value->IsSharedArrayBuffer()) {
            Local<SharedArrayBuffer> arrayBuffer = Local<SharedArrayBuffer>::Cast(value);
            auto contents = arrayBuffer->GetBackingStore();
            length = contents->ByteLength();
            data = (char *) contents->Data();
        } else {
            invalid = true;
        }
    }

    bool isInvalid(const FunctionCallbackInfo<Value> &args) {
        if (invalid) {
            args.GetReturnValue().Set(args.GetIsolate()->ThrowException(v8::Exception::Error(String::NewFromUtf8(args.GetIsolate(), "Text and data can only be passed by String, ArrayBuffer or ArrayBufferView.", NewStringType::kNormal).ToLocalChecked())));
        }
        return invalid;
    }

    std::string_view getString() {
        return {data, length};
    }

    ~NativeString() {
        ref_count--;
        if (allocated) {
            free(data, allocated_size);
        }
    }
};

#endif