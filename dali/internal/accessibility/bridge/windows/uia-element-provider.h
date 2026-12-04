#ifndef DALI_INTERNAL_ACCESSIBILITY_UIA_ELEMENT_PROVIDER_H
#define DALI_INTERNAL_ACCESSIBILITY_UIA_ELEMENT_PROVIDER_H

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
#include <cstdint>

// INTERNAL INCLUDES
#include <dali/devel-api/atspi-interfaces/accessible.h>
#include <dali/internal/accessibility/bridge/windows/uia-common.h>

namespace DALI_NAMESPACE::Accessibility::Uia
{
/**
 * @brief Exposes one Accessible to UI Automation.
 *
 * DALi renders its whole scene into a single window, so every Accessible is published as
 * a fragment of that window rather than as a window of its own. The top level accessible
 * of a window is the fragment root, which additionally answers hit testing and focus
 * queries and is joined to the desktop tree through the host provider of the window.
 *
 * A provider refers to its Accessible by actor id only (@see uia-bridge.h): a client may
 * keep the COM object alive long after the actor is gone, and such a stale provider
 * answers UIA_E_ELEMENTNOTAVAILABLE.
 *
 * The control patterns that do not collide with each other are implemented by the provider
 * itself and offered through GetPatternProvider() according to the interfaces and states
 * of the Accessible. The Text pattern is a separate object. @see TextProvider
 *
 * Providers are cached per actor, so that a client gets the same object for the same
 * element and events can be raised on it.
 *
 * @note Providers are handed to out-of-process clients, which call them on RPC threads.
 * Every method that reads the scene graph runs its work through RunOnEventThread().
 */
class ElementProvider final : public ComObject,
                              public IRawElementProviderSimple,
                              public IRawElementProviderFragment,
                              public IRawElementProviderFragmentRoot,
                              public IInvokeProvider,
                              public IToggleProvider,
                              public IValueProvider,
                              public IRangeValueProvider,
                              public IExpandCollapseProvider,
                              public ISelectionItemProvider,
                              public ISelectionProvider
{
public:
  /**
   * @brief Gets the provider of @p accessible, creating it when there is none yet.
   *
   * @param[in] accessible The accessible to expose
   * @param[in] window The window that hosts the accessible, or nullptr to look it up
   * @return The provider with a reference the caller owns, or nullptr when @p accessible
   * cannot be published (it is not backed by an actor or is not on a window)
   * @note Must be called on the event thread.
   */
  static ElementProvider* Get(Accessible* accessible, HWND window = nullptr);

  /**
   * @brief Disconnects the provider of an accessible that is being destroyed.
   *
   * @param[in] id The actor id of the accessible
   * @note Must be called on the event thread.
   */
  static void Disconnect(uint32_t id);

  /**
   * @brief Disconnects every provider, so that clients drop them.
   * @note Must be called on the event thread.
   */
  static void DisconnectAll();

  /**
   * @brief Gets the actor id of the accessible this provider describes.
   * @return The id
   */
  uint32_t GetId() const
  {
    return mId;
  }

  /**
   * @brief Gets the window that hosts the accessible.
   * @return The window
   */
  HWND GetWindow() const
  {
    return mWindow;
  }

  /**
   * @brief Checks whether this provider is the fragment root of its window.
   * @return True for a fragment root
   */
  bool IsFragmentRoot() const
  {
    return mIsRoot;
  }

  /**
   * @brief Gets the value of a property on the event thread.
   *
   * Used both to answer GetPropertyValue() and to fill in property change events.
   *
   * @param[in] accessible The accessible this provider describes
   * @param[in] propertyId The property
   * @param[out] value The value; VT_EMPTY for an unsupported property
   * @return S_OK, or an error
   */
  HRESULT GetPropertyValueOnEventThread(Accessible& accessible, PROPERTYID propertyId, VARIANT* value);

  // IUnknown

  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** object) override;
  ULONG STDMETHODCALLTYPE   AddRef() override;
  ULONG STDMETHODCALLTYPE   Release() override;

  // IRawElementProviderSimple

  HRESULT STDMETHODCALLTYPE get_ProviderOptions(ProviderOptions* options) override;
  HRESULT STDMETHODCALLTYPE GetPatternProvider(PATTERNID patternId, IUnknown** provider) override;
  HRESULT STDMETHODCALLTYPE GetPropertyValue(PROPERTYID propertyId, VARIANT* value) override;
  HRESULT STDMETHODCALLTYPE get_HostRawElementProvider(IRawElementProviderSimple** provider) override;

  // IRawElementProviderFragment

  HRESULT STDMETHODCALLTYPE Navigate(NavigateDirection direction, IRawElementProviderFragment** provider) override;
  HRESULT STDMETHODCALLTYPE GetRuntimeId(SAFEARRAY** runtimeId) override;
  HRESULT STDMETHODCALLTYPE get_BoundingRectangle(UiaRect* rectangle) override;
  HRESULT STDMETHODCALLTYPE GetEmbeddedFragmentRoots(SAFEARRAY** roots) override;
  HRESULT STDMETHODCALLTYPE SetFocus() override;
  HRESULT STDMETHODCALLTYPE get_FragmentRoot(IRawElementProviderFragmentRoot** root) override;

  // IRawElementProviderFragmentRoot (offered by the fragment root only)

  HRESULT STDMETHODCALLTYPE ElementProviderFromPoint(double x, double y, IRawElementProviderFragment** provider) override;
  HRESULT STDMETHODCALLTYPE GetFocus(IRawElementProviderFragment** provider) override;

  // IInvokeProvider

  HRESULT STDMETHODCALLTYPE Invoke() override;

  // IToggleProvider

  HRESULT STDMETHODCALLTYPE Toggle() override;
  HRESULT STDMETHODCALLTYPE get_ToggleState(ToggleState* state) override;

  // IValueProvider and IRangeValueProvider (get_IsReadOnly is shared)

  HRESULT STDMETHODCALLTYPE SetValue(LPCWSTR value) override;
  HRESULT STDMETHODCALLTYPE get_Value(BSTR* value) override;
  HRESULT STDMETHODCALLTYPE get_IsReadOnly(BOOL* readOnly) override;
  HRESULT STDMETHODCALLTYPE SetValue(double value) override;
  HRESULT STDMETHODCALLTYPE get_Value(double* value) override;
  HRESULT STDMETHODCALLTYPE get_Maximum(double* value) override;
  HRESULT STDMETHODCALLTYPE get_Minimum(double* value) override;
  HRESULT STDMETHODCALLTYPE get_LargeChange(double* value) override;
  HRESULT STDMETHODCALLTYPE get_SmallChange(double* value) override;

  // IExpandCollapseProvider

  HRESULT STDMETHODCALLTYPE Expand() override;
  HRESULT STDMETHODCALLTYPE Collapse() override;
  HRESULT STDMETHODCALLTYPE get_ExpandCollapseState(ExpandCollapseState* state) override;

  // ISelectionItemProvider

  HRESULT STDMETHODCALLTYPE Select() override;
  HRESULT STDMETHODCALLTYPE AddToSelection() override;
  HRESULT STDMETHODCALLTYPE RemoveFromSelection() override;
  HRESULT STDMETHODCALLTYPE get_IsSelected(BOOL* selected) override;
  HRESULT STDMETHODCALLTYPE get_SelectionContainer(IRawElementProviderSimple** container) override;

  // ISelectionProvider

  HRESULT STDMETHODCALLTYPE GetSelection(SAFEARRAY** selection) override;
  HRESULT STDMETHODCALLTYPE get_CanSelectMultiple(BOOL* canSelectMultiple) override;
  HRESULT STDMETHODCALLTYPE get_IsSelectionRequired(BOOL* selectionRequired) override;

private:
  ElementProvider(uint32_t id, HWND window, bool isRoot);
  ~ElementProvider() override;

  /**
   * @brief Runs @p function with the accessible on the event thread.
   *
   * @param[in] function The work, which receives the resolved accessible
   * @return Its result, or UIA_E_ELEMENTNOTAVAILABLE when the accessible is gone
   */
  HRESULT WithAccessible(std::function<HRESULT(Accessible&)> function);

  /**
   * @brief Checks whether this provider supports a control pattern.
   *
   * @param[in] accessible The accessible this provider describes
   * @param[in] patternId The pattern
   * @return True when the pattern applies
   */
  bool SupportsPattern(Accessible& accessible, PATTERNID patternId) const;

  const uint32_t mId;     ///< The actor id of the accessible
  const HWND     mWindow; ///< The window that hosts the accessible
  const bool     mIsRoot; ///< Whether this is the fragment root of the window
};

} //namespace DALI_NAMESPACE::Accessibility::Uia

#endif // DALI_INTERNAL_ACCESSIBILITY_UIA_ELEMENT_PROVIDER_H
