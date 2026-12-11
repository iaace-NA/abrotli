/* Copyright 2026 abrotli authors. Distributed under MIT license.

   Classic V8 addon for pinning ArrayBuffer / SharedArrayBuffer backing stores
   across async threadpool work, matching node:zlib's memory-pinning behavior.

   Built as a separate tiny addon so addon.c remains pure C / ABI-stable
   Node-API. Uses NODE_MODULE_INIT() for worker_threads compatibility. */

#include <node.h>
#include <v8.h>

#include <memory>

namespace {

alignas(sizeof(void*)) const int kPinTag = 0;

struct PinHolder {
  std::shared_ptr<v8::BackingStore> store;
  v8::Global<v8::Object> weak_ref;
};

struct ModuleData {
  v8::Global<v8::ObjectTemplate> handle_tpl;
};

void CleanupModuleData(void* arg) {
  ModuleData* mod = static_cast<ModuleData*>(arg);
  mod->handle_tpl.Reset();
  delete mod;
}

void WeakCallback(const v8::WeakCallbackInfo<PinHolder>& data) {
  PinHolder* holder = data.GetParameter();
  holder->weak_ref.Reset();
  delete holder;
}

void Pin(const v8::FunctionCallbackInfo<v8::Value>& args) {
  v8::Isolate* isolate = args.GetIsolate();
  v8::Local<v8::Context> context = isolate->GetCurrentContext();

  if (args.Length() < 1) {
    isolate->ThrowException(v8::Exception::TypeError(
        v8::String::NewFromUtf8Literal(isolate, "pin: expected 1 argument")));
    return;
  }

  v8::Local<v8::Value> val = args[0];
  v8::Local<v8::Value> buf_val;
  if (val->IsArrayBuffer() || val->IsSharedArrayBuffer()) {
    buf_val = val;
  } else if (val->IsArrayBufferView()) {
    v8::Local<v8::String> key =
        v8::String::NewFromUtf8Literal(isolate, "buffer");
    if (!val.As<v8::Object>()->Get(context, key).ToLocal(&buf_val)) {
      return;
    }
  } else {
    isolate->ThrowException(v8::Exception::TypeError(
        v8::String::NewFromUtf8Literal(
            isolate,
            "pin: expected ArrayBuffer, SharedArrayBuffer, or ArrayBufferView")));
    return;
  }

  std::shared_ptr<v8::BackingStore> store;
  if (buf_val->IsArrayBuffer()) {
    store = buf_val.As<v8::ArrayBuffer>()->GetBackingStore();
  } else if (buf_val->IsSharedArrayBuffer()) {
    store = buf_val.As<v8::SharedArrayBuffer>()->GetBackingStore();
  } else {
    isolate->ThrowException(v8::Exception::TypeError(
        v8::String::NewFromUtf8Literal(
            isolate,
            "pin: view buffer is not an ArrayBuffer or SharedArrayBuffer")));
    return;
  }

  ModuleData* mod =
      static_cast<ModuleData*>(args.Data().As<v8::External>()->Value());
  v8::Local<v8::ObjectTemplate> tpl = mod->handle_tpl.Get(isolate);
  v8::Local<v8::Object> handle;
  if (!tpl->NewInstance(context).ToLocal(&handle)) {
    return;
  }

  PinHolder* holder = new PinHolder{std::move(store), {}};
  handle->SetAlignedPointerInInternalField(
      0, const_cast<int*>(&kPinTag));
  handle->SetAlignedPointerInInternalField(1, holder);
  holder->weak_ref.Reset(isolate, handle);
  holder->weak_ref.SetWeak(holder, WeakCallback,
                           v8::WeakCallbackType::kParameter);
  args.GetReturnValue().Set(handle);
}

void Release(const v8::FunctionCallbackInfo<v8::Value>& args) {
  if (args.Length() < 1 || !args[0]->IsObject()) return;
  v8::Local<v8::Object> obj = args[0].As<v8::Object>();
  if (obj->InternalFieldCount() != 2 ||
      obj->GetAlignedPointerFromInternalField(0) != &kPinTag) {
    return;
  }
  PinHolder* holder = static_cast<PinHolder*>(
      obj->GetAlignedPointerFromInternalField(1));
  if (holder) {
    obj->SetAlignedPointerInInternalField(1, nullptr);
    holder->weak_ref.Reset();
    delete holder;
  }
}

void SetMethod(v8::Local<v8::Context> context, v8::Local<v8::Object> exports,
               const char* name, v8::FunctionCallback cb,
               v8::Local<v8::Value> data) {
  v8::Isolate* isolate = context->GetIsolate();
  v8::Local<v8::Function> fn = v8::FunctionTemplate::New(isolate, cb, data)
                                   ->GetFunction(context)
                                   .ToLocalChecked();
  v8::Local<v8::String> key =
      v8::String::NewFromUtf8(isolate, name, v8::NewStringType::kInternalized)
          .ToLocalChecked();
  exports->Set(context, key, fn).Check();
}

}  // namespace

NODE_MODULE_INIT(/* exports, module, context */) {
  v8::Isolate* isolate = context->GetIsolate();
  ModuleData* mod = new ModuleData();
  v8::Local<v8::ObjectTemplate> tpl = v8::ObjectTemplate::New(isolate);
  tpl->SetInternalFieldCount(2);
  mod->handle_tpl.Reset(isolate, tpl);
  node::AddEnvironmentCleanupHook(isolate, CleanupModuleData, mod);

  v8::Local<v8::External> data = v8::External::New(isolate, mod);
  SetMethod(context, exports, "pin", Pin, data);
  SetMethod(context, exports, "release", Release, v8::Local<v8::Value>());
}
