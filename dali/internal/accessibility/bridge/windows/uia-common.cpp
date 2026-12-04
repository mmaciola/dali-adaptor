/*
 * Copyright (c) 2026 Samsung Electronics Co., Ltd.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 * http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 *
 */

// CLASS HEADER
#include <dali/internal/accessibility/bridge/windows/uia-common.h>

// EXTERNAL INCLUDES
#include <condition_variable>
#include <memory>
#include <mutex>

// INTERNAL INCLUDES
#include <dali/integration-api/debug.h>

namespace DALI_NAMESPACE::Accessibility::Uia
{
namespace
{
/**
 * @brief How long a marshalled request waits for the event thread.
 *
 * A screen reader keeps querying the provider while the application renders, so a request
 * that cannot be served promptly is better abandoned than left blocking an RPC thread.
 */
constexpr UINT SYNC_REQUEST_TIMEOUT = 2000u;

/**
 * @brief One request marshalled from an RPC thread to the event thread.
 *
 * Shared between the two threads: the caller may give up on the request (timeout) while
 * the message carrying it is still queued, so the request has to outlive the caller.
 */
struct SyncRequest
{
  enum class State
  {
    PENDING,   ///< Queued, not picked up yet
    RUNNING,   ///< The event thread is executing the function
    DONE,      ///< Finished, the result is valid
    CANCELLED, ///< The caller gave up; the function must not run any more
  };

  std::function<HRESULT()> function;
  HRESULT                  result{ELEMENT_NOT_AVAILABLE};
  State                    state{State::PENDING};
  std::mutex               mutex;
  std::condition_variable  condition;
};

using SyncRequestPtr = std::shared_ptr<SyncRequest>;

} // unnamed namespace

ULONG ComObject::InternalAddRef()
{
  return static_cast<ULONG>(InterlockedIncrement(&mReferenceCount));
}

ULONG ComObject::InternalRelease()
{
  const ULONG referenceCount = static_cast<ULONG>(InterlockedDecrement(&mReferenceCount));
  if(referenceCount == 0u)
  {
    delete this;
  }
  return referenceCount;
}

bool ComObject::TryAddRef()
{
  LONG current = mReferenceCount;
  while(current > 0)
  {
    const LONG previous = InterlockedCompareExchange(&mReferenceCount, current + 1, current);
    if(previous == current)
    {
      return true;
    }
    current = previous;
  }
  return false;
}

BSTR MakeBstr(const std::string& utf8)
{
  if(utf8.empty())
  {
    return nullptr;
  }

  const int inputLength = static_cast<int>(utf8.size());
  const int wideLength  = MultiByteToWideChar(CP_UTF8, 0, utf8.data(), inputLength, nullptr, 0);
  if(wideLength <= 0)
  {
    return nullptr;
  }

  BSTR result = SysAllocStringLen(nullptr, static_cast<UINT>(wideLength));
  if(!result)
  {
    return nullptr;
  }

  if(MultiByteToWideChar(CP_UTF8, 0, utf8.data(), inputLength, result, wideLength) != wideLength)
  {
    SysFreeString(result);
    return nullptr;
  }

  return result;
}

std::string ToUtf8(const wchar_t* wide, int length)
{
  if(!wide || length == 0)
  {
    return {};
  }

  const int required = WideCharToMultiByte(CP_UTF8, 0, wide, length, nullptr, 0, nullptr, nullptr);
  if(required <= 0)
  {
    return {};
  }

  std::string result(static_cast<size_t>(required), 0);
  WideCharToMultiByte(CP_UTF8, 0, wide, length, &result[0], required, nullptr, nullptr);

  // A null terminated input yields the terminator as well.
  if(length < 0 && !result.empty() && result.back() == 0)
  {
    result.pop_back();
  }

  return result;
}

HRESULT MakeVariantString(const std::string& utf8, VARIANT* value)
{
  if(utf8.empty())
  {
    value->vt = VT_EMPTY;
    return S_OK;
  }

  BSTR text = MakeBstr(utf8);
  if(!text)
  {
    value->vt = VT_EMPTY;
    return E_OUTOFMEMORY;
  }

  value->vt      = VT_BSTR;
  value->bstrVal = text;
  return S_OK;
}

void MakeVariantBool(bool boolean, VARIANT* value)
{
  value->vt      = VT_BOOL;
  value->boolVal = boolean ? VARIANT_TRUE : VARIANT_FALSE;
}

void MakeVariantInt(int integer, VARIANT* value)
{
  value->vt   = VT_I4;
  value->lVal = integer;
}

void MakeVariantDouble(double number, VARIANT* value)
{
  value->vt     = VT_R8;
  value->dblVal = number;
}

void MakeVariantUnknown(IUnknown* object, VARIANT* value)
{
  if(!object)
  {
    value->vt = VT_EMPTY;
    return;
  }

  value->vt      = VT_UNKNOWN;
  value->punkVal = object;
}

HRESULT MakeRuntimeId(const int* values, int count, SAFEARRAY** result)
{
  *result = nullptr;

  SAFEARRAY* array = SafeArrayCreateVector(VT_I4, 0, static_cast<ULONG>(count));
  if(!array)
  {
    return E_OUTOFMEMORY;
  }

  for(LONG index = 0; index < count; ++index)
  {
    int value = values[index];
    if(FAILED(SafeArrayPutElement(array, &index, &value)))
    {
      SafeArrayDestroy(array);
      return E_OUTOFMEMORY;
    }
  }

  *result = array;
  return S_OK;
}

HRESULT MakeUnknownArray(const std::vector<IUnknown*>& objects, SAFEARRAY** result)
{
  *result = nullptr;

  ULONG count = 0u;
  for(IUnknown* object : objects)
  {
    count += object ? 1u : 0u;
  }

  SAFEARRAY* array = SafeArrayCreateVector(VT_UNKNOWN, 0, count);
  if(!array)
  {
    for(IUnknown* object : objects)
    {
      if(object)
      {
        object->Release();
      }
    }
    return E_OUTOFMEMORY;
  }

  LONG index = 0;
  for(IUnknown* object : objects)
  {
    if(!object)
    {
      continue;
    }

    // SafeArrayPutElement takes a reference of its own.
    SafeArrayPutElement(array, &index, object);
    object->Release();
    ++index;
  }

  *result = array;
  return S_OK;
}

HRESULT MakeDoubleArray(const std::vector<double>& values, SAFEARRAY** result)
{
  *result = nullptr;

  SAFEARRAY* array = SafeArrayCreateVector(VT_R8, 0, static_cast<ULONG>(values.size()));
  if(!array)
  {
    return E_OUTOFMEMORY;
  }

  for(LONG index = 0; index < static_cast<LONG>(values.size()); ++index)
  {
    double value = values[static_cast<size_t>(index)];
    SafeArrayPutElement(array, &index, &value);
  }

  *result = array;
  return S_OK;
}

HRESULT RunOnEventThread(HWND window, std::function<HRESULT()> function)
{
  if(!window || !IsWindow(window))
  {
    return ELEMENT_NOT_AVAILABLE;
  }

  if(GetWindowThreadProcessId(window, nullptr) == GetCurrentThreadId())
  {
    return function();
  }

  auto request      = std::make_shared<SyncRequest>();
  request->function = std::move(function);

  // The token is owned by the message from here on: ExecuteSyncRequest() deletes it. Should
  // the message never be delivered (the window was destroyed in the meantime), the token
  // leaks, which is the price for never touching freed memory.
  auto* token = new SyncRequestPtr(request);

  DWORD_PTR  messageResult = 0u;
  const auto sent          = SendMessageTimeout(window,
                                       WIN_UIA_SYNC_EVENT,
                                       reinterpret_cast<WPARAM>(token),
                                       0,
                                       SMTO_ABORTIFHUNG | SMTO_ERRORONEXIT,
                                       SYNC_REQUEST_TIMEOUT,
                                       &messageResult);

  std::unique_lock<std::mutex> lock(request->mutex);
  if(sent == 0)
  {
    if(request->state == SyncRequest::State::PENDING)
    {
      // Not picked up: make sure it never runs, as the caller's outputs are about to go.
      request->state = SyncRequest::State::CANCELLED;
      DALI_LOG_DEBUG_INFO("UIA request was not served: the event thread did not answer\n");
      return ELEMENT_NOT_AVAILABLE;
    }
  }

  // Either served, or picked up just as the wait timed out: wait for it to finish.
  request->condition.wait(lock, [&request]() { return request->state == SyncRequest::State::DONE; });
  return request->result;
}

void ExecuteSyncRequest(uintptr_t token)
{
  std::unique_ptr<SyncRequestPtr> owner(reinterpret_cast<SyncRequestPtr*>(token));
  if(!owner || !*owner)
  {
    return;
  }

  SyncRequest& request = **owner;
  {
    std::lock_guard<std::mutex> lock(request.mutex);
    if(request.state != SyncRequest::State::PENDING)
    {
      return;
    }
    request.state = SyncRequest::State::RUNNING;
  }

  const HRESULT result = request.function ? request.function() : ELEMENT_NOT_AVAILABLE;

  {
    std::lock_guard<std::mutex> lock(request.mutex);
    request.result = result;
    request.state  = SyncRequest::State::DONE;
  }
  request.condition.notify_all();
}

} //namespace DALI_NAMESPACE::Accessibility::Uia
