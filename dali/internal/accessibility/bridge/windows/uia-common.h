#ifndef DALI_INTERNAL_ACCESSIBILITY_UIA_COMMON_H
#define DALI_INTERNAL_ACCESSIBILITY_UIA_COMMON_H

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

// EXTERNAL INCLUDES
#include <windows.h>
// WIN32_LEAN_AND_MEAN keeps windows.h from pulling in COM, which uiautomation.h needs for
// the "interface" keyword, IUnknown, BSTR and SAFEARRAY.
#include <objbase.h>
#include <oleauto.h>
#include <uiautomation.h>
#include <functional>
#include <string>
#include <vector>

// The Win32 headers define macros that collide with DALi identifiers
// (Dali::Integration::Log::ERROR, State::OPAQUE, Dali::EnvironmentVariable::GetEnvironmentVariable).
#ifdef ERROR
#undef ERROR
#endif
#ifdef OPAQUE
#undef OPAQUE
#endif
#ifdef TRANSPARENT
#undef TRANSPARENT
#endif
#ifdef GetEnvironmentVariable
#undef GetEnvironmentVariable
#endif

// INTERNAL INCLUDES
#include <dali/internal/accessibility/bridge/windows/uia-accessibility.h>

namespace DALI_NAMESPACE::Accessibility::Uia
{
/**
 * @brief UIA_E_ELEMENTNOTAVAILABLE as an HRESULT.
 *
 * The SDK defines the UIA error codes as unsigned literals, which do not convert to HRESULT
 * without a narrowing conversion.
 */
constexpr HRESULT ELEMENT_NOT_AVAILABLE = static_cast<HRESULT>(UIA_E_ELEMENTNOTAVAILABLE);

/**
 * @brief UIA_E_INVALIDOPERATION as an HRESULT.
 */
constexpr HRESULT INVALID_OPERATION = static_cast<HRESULT>(UIA_E_INVALIDOPERATION);

/**
 * @brief Reference counted base class for the UI Automation provider objects.
 *
 * The providers are COM objects handed out to out-of-process clients, so their lifetime
 * is controlled by the client and the final Release() may well arrive on an RPC thread.
 */
class ComObject
{
public:
  /**
   * @brief Increments the reference count.
   * @return The new reference count
   */
  ULONG InternalAddRef();

  /**
   * @brief Decrements the reference count and destroys the object when it drops to zero.
   * @return The new reference count
   */
  ULONG InternalRelease();

  /**
   * @brief Increments the reference count unless the object is already being destroyed.
   *
   * Used by caches that hold a provider without owning it: the last Release() may race
   * with a lookup on another thread.
   *
   * @return True when a reference was taken
   */
  bool TryAddRef();

protected:
  ComObject()          = default;
  virtual ~ComObject() = default;

  ComObject(const ComObject&)            = delete;
  ComObject(ComObject&&)                 = delete;
  ComObject& operator=(const ComObject&) = delete;
  ComObject& operator=(ComObject&&)      = delete;

private:
  volatile LONG mReferenceCount{1};
};

/**
 * @brief Converts a UTF-8 string to a newly allocated BSTR.
 *
 * @param[in] utf8 The string to convert
 * @return The BSTR, which the caller owns, or nullptr when @p utf8 is empty or malformed
 */
BSTR MakeBstr(const std::string& utf8);

/**
 * @brief Converts a UTF-16 string to UTF-8.
 *
 * @param[in] wide The string to convert, which need not be null terminated
 * @param[in] length The number of UTF-16 code units, or -1 for a null terminated string
 * @return The UTF-8 string
 */
std::string ToUtf8(const wchar_t* wide, int length);

/**
 * @brief Stores a UTF-8 string in a VARIANT as VT_BSTR.
 *
 * An empty string yields VT_EMPTY, which tells UI Automation that the property is not
 * supported rather than reporting it as present but blank.
 *
 * @param[in] utf8 The string to store
 * @param[out] value The variant to fill in
 * @return S_OK, or E_OUTOFMEMORY when the string could not be allocated
 */
HRESULT MakeVariantString(const std::string& utf8, VARIANT* value);

/**
 * @brief Stores a boolean in a VARIANT as VT_BOOL.
 *
 * @param[in] boolean The value to store
 * @param[out] value The variant to fill in
 */
void MakeVariantBool(bool boolean, VARIANT* value);

/**
 * @brief Stores an integer in a VARIANT as VT_I4.
 *
 * @param[in] integer The value to store
 * @param[out] value The variant to fill in
 */
void MakeVariantInt(int integer, VARIANT* value);

/**
 * @brief Stores a floating point number in a VARIANT as VT_R8.
 *
 * @param[in] number The value to store
 * @param[out] value The variant to fill in
 */
void MakeVariantDouble(double number, VARIANT* value);

/**
 * @brief Stores a COM object in a VARIANT as VT_UNKNOWN, taking over its reference.
 *
 * @param[in] object The object, or nullptr for VT_EMPTY
 * @param[out] value The variant to fill in
 */
void MakeVariantUnknown(IUnknown* object, VARIANT* value);

/**
 * @brief Builds the SAFEARRAY of VT_I4 that GetRuntimeId() has to return.
 *
 * @param[in] values The runtime id elements
 * @param[in] count The number of elements
 * @param[out] result The resulting safe array, which the caller owns
 * @return S_OK on success, E_OUTOFMEMORY otherwise
 */
HRESULT MakeRuntimeId(const int* values, int count, SAFEARRAY** result);

/**
 * @brief Builds a SAFEARRAY of VT_UNKNOWN, taking over a reference to every element.
 *
 * @param[in] objects The elements; null entries are skipped
 * @param[out] result The resulting safe array, which the caller owns
 * @return S_OK on success, E_OUTOFMEMORY otherwise
 */
HRESULT MakeUnknownArray(const std::vector<IUnknown*>& objects, SAFEARRAY** result);

/**
 * @brief Builds a SAFEARRAY of VT_R8.
 *
 * @param[in] values The elements
 * @param[out] result The resulting safe array, which the caller owns
 * @return S_OK on success, E_OUTOFMEMORY otherwise
 */
HRESULT MakeDoubleArray(const std::vector<double>& values, SAFEARRAY** result);

/**
 * @brief Runs @p function on the thread that owns @p window and returns its result.
 *
 * All DALi windows are owned by the event thread, which is the only thread allowed to read
 * the scene graph. When the caller already runs there, @p function is invoked directly.
 *
 * The function is guaranteed not to run after this returns: a request the event thread
 * has not picked up in time is cancelled, and one that is already running is waited for.
 * The function may therefore safely write to the caller's output parameters.
 *
 * @param[in] window The window whose thread runs the work
 * @param[in] function The work to run
 * @return The value returned by @p function, or UIA_E_ELEMENTNOTAVAILABLE when the event
 * thread could not be reached
 */
HRESULT RunOnEventThread(HWND window, std::function<HRESULT()> function);

} //namespace DALI_NAMESPACE::Accessibility::Uia

#endif // DALI_INTERNAL_ACCESSIBILITY_UIA_COMMON_H
