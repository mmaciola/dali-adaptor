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
#include <dali/internal/accessibility/bridge/windows/uia-bridge.h>

// EXTERNAL INCLUDES
#include <dali/public-api/actors/actor.h>
#include <dali/public-api/adaptor-framework/window.h>
#include <dali/public-api/object/any.h>
#include <algorithm>
#include <cstdlib>
#include <map>
#include <string>
#include <vector>

// INTERNAL INCLUDES
#include <dali/devel-api/adaptor-framework/environment-variable.h>
#include <dali/devel-api/atspi-interfaces/value.h>
#include <dali/integration-api/debug.h>
#include <dali/internal/accessibility/bridge/dummy/dummy-atspi.h>
#include <dali/internal/system/common/environment-variables.h>
#include <dali/internal/window-system/windows/platform-implement-win.h>

// Last: the Win32 headers it pulls in define macros (OPAQUE, interface) that break the
// accessibility headers. @see uia-common.h
#include <dali/internal/accessibility/bridge/windows/uia-element-provider.h>

using Dali::Integration::Accessibility::Bridge;

namespace DALI_NAMESPACE::Accessibility::Uia
{
namespace
{
using Dali::Integration::Accessibility::State;

/**
 * @brief Signature of UiaRaiseNotificationEvent().
 *
 * Resolved at run time, as it only exists since Windows 10 version 1709. The enumerations
 * are passed as plain integers so that this builds against older SDK headers as well.
 */
using RaiseNotificationEventFunction = HRESULT(WINAPI*)(IRawElementProviderSimple*, int, int, BSTR, BSTR);

constexpr int NOTIFICATION_KIND_OTHER                    = 4; ///< NotificationKind_Other
constexpr int NOTIFICATION_PROCESSING_ALL                = 2; ///< NotificationProcessing_All
constexpr int NOTIFICATION_PROCESSING_IMPORTANT_MOST_REC = 1; ///< NotificationProcessing_ImportantMostRecent

RaiseNotificationEventFunction GetRaiseNotificationEvent()
{
  static RaiseNotificationEventFunction function = []() -> RaiseNotificationEventFunction
  {
    HMODULE module = GetModuleHandleW(L"uiautomationcore.dll");
    return module ? reinterpret_cast<RaiseNotificationEventFunction>(GetProcAddress(module, "UiaRaiseNotificationEvent")) : nullptr;
  }();
  return function;
}

/**
 * @brief Owns one reference to a provider for the duration of a scope.
 */
struct ProviderReference
{
  explicit ProviderReference(ElementProvider* provider)
  : mProvider(provider)
  {
  }

  ~ProviderReference()
  {
    if(mProvider)
    {
      mProvider->Release();
    }
  }

  ProviderReference(const ProviderReference&)            = delete;
  ProviderReference& operator=(const ProviderReference&) = delete;

  explicit operator bool() const
  {
    return mProvider != nullptr;
  }

  ElementProvider* operator->() const
  {
    return mProvider;
  }

  IRawElementProviderSimple* Simple() const
  {
    return static_cast<IRawElementProviderSimple*>(mProvider);
  }

  ElementProvider* mProvider;
};

/**
 * @brief Publishes the DALi accessibility tree through UI Automation.
 *
 * Unlike the AT-SPI bridge, which has to register itself on a bus and mirror the tree over
 * D-Bus, a UI Automation provider is pulled: the client asks the window for a provider
 * (WM_GETOBJECT) and walks the tree from there. The bridge therefore owns the accessible
 * objects, knows which accessible is the root of which window, tracks the focus and turns
 * the DALi accessibility events into UI Automation events.
 */
class BridgeUia : public Bridge
{
public:
  BridgeUia()           = default;
  ~BridgeUia() override = default;

  /**
   * @brief Brings the bridge up when a UI Automation client appears.
   *
   * Called while answering WM_GETOBJECT, which is how a client announces itself. Bringing
   * the bridge up emits the enabled signal, upon which every window registers its root
   * layer through AddTopLevelWindow(), so the tree is ready by the time this returns.
   */
  void EnsureUp()
  {
    if(!mIsApplicationRunning || mIsScreenReaderSuppressed)
    {
      return;
    }

    ForceUp();
  }

  const std::vector<Accessible*>& GetTopLevelWindows() const
  {
    return mTopLevelWindows;
  }

  uint32_t GetFocusedId() const
  {
    return mFocusedId;
  }

  Dali::SharedPtr<Accessible> GetAccessibleById(uint32_t id) const
  {
    const auto iter = mAccessibles.find(id);
    return iter != mAccessibles.end() ? iter->second : Dali::SharedPtr<Accessible>();
  }

  // Accessible registry

  bool AddAccessible(uint32_t actorId, Dali::SharedPtr<Accessible> accessible) override
  {
    mAccessibles[actorId] = std::move(accessible);
    return true;
  }

  void RemoveAccessible(uint32_t actorId) override
  {
    if(mFocusedId == actorId)
    {
      mFocusedId = 0u;
    }

    // A client may still hold the provider; disconnecting makes it drop the element.
    if(mIsEnabled)
    {
      ElementProvider::Disconnect(actorId);
    }

    mAccessibles.erase(actorId);
  }

  Dali::SharedPtr<Accessible> GetAccessible(Dali::Actor actor) const override
  {
    if(!actor)
    {
      return {};
    }

    return GetAccessibleById(static_cast<uint32_t>(actor.GetProperty<int>(Dali::Actor::Property::ID)));
  }

  Dali::SharedPtr<Accessible> GetAccessible(const std::string& path) const override
  {
    char*          end     = nullptr;
    const uint32_t actorId = static_cast<uint32_t>(std::strtoul(path.c_str(), &end, 10));
    if(end == path.c_str() || (end && *end != 0))
    {
      return {};
    }

    return GetAccessibleById(actorId);
  }

  bool ShouldIncludeHidden() const override
  {
    // UI Automation has no equivalent of the AT-SPI "include hidden" query: an element
    // that is not shown is reported through the IsOffscreen property instead.
    return false;
  }

  // Tree roots

  void AddTopLevelWindow(Accessible* object) override
  {
    if(!object || std::find(mTopLevelWindows.begin(), mTopLevelWindows.end(), object) != mTopLevelWindows.end())
    {
      return;
    }

    mTopLevelWindows.push_back(object);
    SetIsOnRootLevel(object);
  }

  void RemoveTopLevelWindow(Accessible* object) override
  {
    mTopLevelWindows.erase(std::remove(mTopLevelWindows.begin(), mTopLevelWindows.end(), object), mTopLevelWindows.end());
  }

  Accessible* GetApplication() const override
  {
    // UI Automation models the application through the window host provider, so the tree
    // has no application node of its own.
    return nullptr;
  }

  Accessible* FindByPath(const std::string& path) const override
  {
    auto accessible = GetAccessible(path);
    return accessible ? accessible.Get() : nullptr;
  }

  void SetApplicationName(std::string name) override
  {
    mApplicationName = std::move(name);
  }

  void SetToolkitName(std::string_view toolkitName) override
  {
    mToolkitName = std::string{toolkitName};
  }

  // Activation

  void Initialize() override
  {
    // The bridge is brought up by the first WM_GETOBJECT rather than here: a UI Automation
    // provider is only ever asked for by a client.
    mIsApplicationRunning = true;
  }

  void Terminate() override
  {
    ForceDown();
    mIsApplicationRunning = false;
  }

  ForceUpResult ForceUp() override
  {
    const ForceUpResult result = Bridge::ForceUp();
    if(result == ForceUpResult::ALREADY_UP)
    {
      return result;
    }

    mIsEnabled = true;
    DALI_LOG_RELEASE_INFO("UI Automation bridge is up\n");

    // Every window registers its root layer in response to this.
    mEnabledSignal.Emit();

    return ForceUpResult::JUST_STARTED;
  }

  void ForceDown() override
  {
    if(!mData)
    {
      return;
    }

    mIsEnabled = false;
    mDisabledSignal.Emit();

    ElementProvider::DisconnectAll();

    mTopLevelWindows.clear();
    mAccessibles.clear();
    mFocusedId = 0u;
    mData      = {};
  }

  void ApplicationPaused() override
  {
    mIsApplicationRunning = false;
  }

  void ApplicationResumed() override
  {
    mIsApplicationRunning = true;
  }

  void SuppressScreenReader(bool suppress) override
  {
    if(mIsScreenReaderSuppressed == suppress)
    {
      return;
    }

    mIsScreenReaderSuppressed = suppress;
    if(suppress)
    {
      ForceDown();
    }
  }

  bool GetScreenReaderEnabled() override
  {
    // UI Automation does not distinguish a screen reader from any other client, so the
    // answer is whether anything at all is listening.
    return !mIsScreenReaderSuppressed && UiaClientsAreListening() != FALSE;
  }

  bool IsEnabled() override
  {
    return mIsEnabled;
  }

  const std::string& GetBusName() const override
  {
    // A bus name is an AT-SPI concept; UI Automation addresses a provider by its window.
    static const std::string busName{};
    return busName;
  }

  // Window notifications
  //
  // The window itself is published by its host provider, which raises the window events.
  // Only the focus inside the window has to be reported, as the host knows nothing of it.

  void WindowCreated(Dali::Window window) override
  {
  }

  void WindowShown(Dali::Window window) override
  {
  }

  void WindowHidden(Dali::Window window) override
  {
  }

  void WindowFocused(Dali::Window window) override
  {
    if(auto focused = GetAccessibleById(mFocusedId))
    {
      RaiseEvent(focused.Get(), UIA_AutomationFocusChangedEventId);
    }
  }

  void WindowUnfocused(Dali::Window window) override
  {
  }

  void WindowMinimized(Dali::Window window) override
  {
  }

  void WindowRestored(Dali::Window window, Dali::Devel::Accessibility::WindowRestoreType detail) override
  {
  }

  void WindowMaximized(Dali::Window window) override
  {
  }

  // Events

  void EmitCursorMoved(Accessible* obj, unsigned int cursorPosition) override
  {
    RaiseEvent(obj, UIA_Text_TextSelectionChangedEventId);
  }

  void EmitActiveDescendantChanged(Accessible* obj, Accessible* child) override
  {
    if(const uint32_t id = GetAccessibleId(child))
    {
      mFocusedId = id;
      RaiseEvent(child, UIA_AutomationFocusChangedEventId);
    }
  }

  void EmitTextChanged(Accessible* obj, Dali::Devel::Accessibility::TextChangedState state, unsigned int position, unsigned int length, const std::string& content) override
  {
    RaiseEvent(obj, UIA_Text_TextChangedEventId);
    RaiseProperty(obj, UIA_ValueValuePropertyId);
  }

  void EmitMovedOutOfScreen(Accessible* obj, Dali::Devel::Accessibility::ScreenRelativeMoveType type) override
  {
    RaiseProperty(obj, UIA_IsOffscreenPropertyId);
  }

  void EmitScrollStarted(Accessible* obj) override
  {
  }

  void EmitScrollFinished(Accessible* obj) override
  {
    // What is on screen below a scrolled container changed.
    RaiseStructureChanged(obj);
  }

  void EmitStateChanged(Dali::SharedPtr<Accessible> obj, Dali::Integration::Accessibility::State state, int newValue, int reserved) override
  {
    Accessible* accessible = obj.Get();
    if(!accessible)
    {
      return;
    }

    switch(state)
    {
      case State::FOCUSED:
      {
        const uint32_t id = GetAccessibleId(accessible);
        if(newValue)
        {
          mFocusedId = id;
          RaiseProperty(accessible, UIA_HasKeyboardFocusPropertyId);
          RaiseEvent(accessible, UIA_AutomationFocusChangedEventId);
        }
        else if(mFocusedId == id)
        {
          mFocusedId = 0u;
          RaiseProperty(accessible, UIA_HasKeyboardFocusPropertyId);
        }
        break;
      }

      case State::CHECKED:
      case State::PRESSED:
      case State::INDETERMINATE:
      {
        RaiseProperty(accessible, UIA_ToggleToggleStatePropertyId);
        RaiseProperty(accessible, UIA_SelectionItemIsSelectedPropertyId);
        if(state == State::CHECKED && newValue)
        {
          RaiseEvent(accessible, UIA_SelectionItem_ElementSelectedEventId);
        }
        break;
      }

      case State::SELECTED:
      {
        RaiseProperty(accessible, UIA_SelectionItemIsSelectedPropertyId);
        RaiseEvent(accessible, newValue ? UIA_SelectionItem_ElementSelectedEventId : UIA_SelectionItem_ElementRemovedFromSelectionEventId);
        break;
      }

      case State::EXPANDED:
      {
        RaiseProperty(accessible, UIA_ExpandCollapseExpandCollapseStatePropertyId);
        break;
      }

      case State::ENABLED:
      case State::SENSITIVE:
      {
        RaiseProperty(accessible, UIA_IsEnabledPropertyId);
        break;
      }

      case State::FOCUSABLE:
      {
        RaiseProperty(accessible, UIA_IsKeyboardFocusablePropertyId);
        break;
      }

      case State::SHOWING:
      case State::VISIBLE:
      {
        RaiseProperty(accessible, UIA_IsOffscreenPropertyId);
        RaiseStructureChanged(accessible->GetParent());
        break;
      }

      default:
      {
        break;
      }
    }
  }

  void Emit(Accessible* obj, Dali::Devel::Accessibility::WindowEvent event, unsigned int detail) override
  {
    // Window events are raised by the host provider of the window.
  }

  void Emit(Dali::SharedPtr<Accessible> obj, Dali::Devel::Accessibility::ObjectPropertyChangeEvent event) override
  {
    using Dali::Devel::Accessibility::ObjectPropertyChangeEvent;

    Accessible* accessible = obj.Get();
    if(!accessible)
    {
      return;
    }

    switch(event)
    {
      case ObjectPropertyChangeEvent::NAME:
      {
        RaiseProperty(accessible, UIA_NamePropertyId);
        break;
      }
      case ObjectPropertyChangeEvent::DESCRIPTION:
      {
        RaiseProperty(accessible, UIA_FullDescriptionPropertyId);
        RaiseProperty(accessible, UIA_HelpTextPropertyId);
        break;
      }
      case ObjectPropertyChangeEvent::VALUE:
      {
        RaiseProperty(accessible, accessible->GetFeature<Value>() ? UIA_RangeValueValuePropertyId : UIA_ValueValuePropertyId);
        break;
      }
      case ObjectPropertyChangeEvent::ROLE:
      {
        RaiseProperty(accessible, UIA_ControlTypePropertyId);
        RaiseProperty(accessible, UIA_LocalizedControlTypePropertyId);
        break;
      }
      case ObjectPropertyChangeEvent::PARENT:
      {
        RaiseStructureChanged(accessible->GetParent());
        break;
      }
    }
  }

  void EmitBoundsChanged(Dali::SharedPtr<Accessible> obj, Dali::BoundsInteger rect) override
  {
    // Clients read the bounds when they need them; reporting every layout change would
    // flood them.
  }

  void EmitPostRender(Dali::SharedPtr<Accessible> obj) override
  {
  }

  bool EmitKeyEvent(Dali::KeyEvent keyEvent, std::function<void(Dali::KeyEvent, bool)> callback) override
  {
    // A UI Automation client cannot consume a key event on the application's behalf, so
    // every key stays with the application.
    return false;
  }

  // Direct reading
  //
  // Mapped onto a notification event, which the screen reader speaks. A UI Automation
  // client owns its speech queue and reports nothing back, so the reading callback is
  // never called, and pausing and stopping are not offered to providers.

  void Say(const std::string& text, bool discardable, std::function<void(std::string)> callback) override
  {
    auto raise = GetRaiseNotificationEvent();
    if(!raise || text.empty() || !CanRaise())
    {
      return;
    }

    Accessible* source = GetAccessibleById(mFocusedId).Get();
    if(!source && !mTopLevelWindows.empty())
    {
      source = mTopLevelWindows.front();
    }

    ProviderReference provider(ElementProvider::Get(source));
    if(!provider)
    {
      return;
    }

    BSTR message  = MakeBstr(text);
    BSTR activity = SysAllocString(L"DALi.Say");
    if(message && activity)
    {
      raise(provider.Simple(), NOTIFICATION_KIND_OTHER, discardable ? NOTIFICATION_PROCESSING_IMPORTANT_MOST_REC : NOTIFICATION_PROCESSING_ALL, message, activity);
    }
    SysFreeString(message);
    SysFreeString(activity);
  }

  void Pause() override
  {
  }

  void Resume() override
  {
  }

  void StopReading(bool alsoNonDiscardable) override
  {
  }

  // Tizen widget embedding
  //
  // Sockets and bus names only exist to let one AT-SPI application graft its tree into
  // another; a UI Automation client crosses a process boundary through the window tree.

  void RegisterDefaultLabel(Dali::Actor actor) override
  {
  }

  void UnregisterDefaultLabel(Dali::Actor actor) override
  {
  }

  Accessible* GetDefaultLabel(Accessible* root) override
  {
    return nullptr;
  }

  Dali::Devel::Accessibility::Address EmbedSocket(const Dali::Devel::Accessibility::Address& plug, const Dali::Devel::Accessibility::Address& socket) override
  {
    return {};
  }

  void UnembedSocket(const Dali::Devel::Accessibility::Address& plug, const Dali::Devel::Accessibility::Address& socket) override
  {
  }

  void SetSocketOffset(ProxyAccessible* socket, std::int32_t x, std::int32_t y) override
  {
  }

  void SetExtentsOffset(std::int32_t x, std::int32_t y) override
  {
  }

  void SetPreferredBusName(std::string_view preferredBusName) override
  {
  }

private:
  /**
   * @brief Checks whether raising an event is worth the effort.
   */
  bool CanRaise() const
  {
    return mIsEnabled && UiaClientsAreListening() != FALSE;
  }

  /**
   * @brief Raises an automation event on the provider of @p accessible.
   */
  void RaiseEvent(Accessible* accessible, EVENTID eventId)
  {
    if(!accessible || !CanRaise())
    {
      return;
    }

    ProviderReference provider(ElementProvider::Get(accessible));
    if(provider)
    {
      UiaRaiseAutomationEvent(provider.Simple(), eventId);
    }
  }

  /**
   * @brief Reports the current value of a property of @p accessible.
   *
   * The previous value is not tracked; UI Automation accepts VT_EMPTY for it.
   */
  void RaiseProperty(Accessible* accessible, PROPERTYID propertyId)
  {
    if(!accessible || !CanRaise())
    {
      return;
    }

    ProviderReference provider(ElementProvider::Get(accessible));
    if(!provider)
    {
      return;
    }

    VARIANT oldValue;
    VARIANT newValue;
    VariantInit(&oldValue);
    if(SUCCEEDED(provider->GetPropertyValueOnEventThread(*accessible, propertyId, &newValue)) && newValue.vt != VT_EMPTY)
    {
      UiaRaiseAutomationPropertyChangedEvent(provider.Simple(), propertyId, oldValue, newValue);
    }
    VariantClear(&newValue);
  }

  /**
   * @brief Tells clients that the children of @p accessible have to be read again.
   */
  void RaiseStructureChanged(Accessible* accessible)
  {
    if(!accessible || !CanRaise())
    {
      return;
    }

    ProviderReference provider(ElementProvider::Get(accessible));
    if(provider)
    {
      UiaRaiseStructureChangedEvent(provider.Simple(), StructureChangeType_ChildrenInvalidated, nullptr, 0);
    }
  }

  std::map<uint32_t, Dali::SharedPtr<Accessible>> mAccessibles;     ///< Actor id to accessible
  std::vector<Accessible*>                        mTopLevelWindows; ///< Root layer of each window
  std::string                                     mApplicationName;
  std::string                                     mToolkitName{"dali"};
  uint32_t                                        mFocusedId{0u}; ///< The accessible with the keyboard focus
  bool                                            mIsEnabled{false};
  bool                                            mIsApplicationRunning{false};
  bool                                            mIsScreenReaderSuppressed{false};
};

/**
 * @brief Gets the bridge as a UI Automation bridge.
 *
 * @return The bridge, or nullptr when accessibility is disabled and the dummy bridge is
 * installed instead
 */
BridgeUia* GetBridgeUia()
{
  auto bridge = Bridge::GetCurrentBridge();

  return bridge ? dynamic_cast<BridgeUia*>(bridge.Get()) : nullptr;
}

bool gInitializedBridge = false;

/**
 * @brief Creates the bridge instance.
 *
 * @return The UI Automation bridge, or the dummy bridge when accessibility was disabled
 * through the environment
 */
Dali::SharedPtr<Bridge> CreateBridge()
{
  gInitializedBridge = true;

  const char* disabled = Dali::EnvironmentVariable::GetEnvironmentVariable(DALI_ENV_DISABLE_ATSPI);
  if(disabled && std::atoi(disabled) != 0)
  {
    DALI_LOG_DEBUG_INFO("Accessibility disabled by environment. Return dummy instance\n");
    return Dali::Accessibility::DummyBridge::GetInstance();
  }

  return Dali::MakeShared<BridgeUia>();
}

} // unnamed namespace

uint32_t GetAccessibleId(const Accessible* accessible)
{
  if(!accessible || accessible->IsProxy())
  {
    return 0u;
  }

  Dali::Actor actor = accessible->GetInternalActor();
  return actor ? static_cast<uint32_t>(actor.GetProperty<int>(Dali::Actor::Property::ID)) : 0u;
}

Dali::SharedPtr<Accessible> GetAccessibleById(uint32_t id)
{
  BridgeUia* bridge = GetBridgeUia();
  return (bridge && id != 0u) ? bridge->GetAccessibleById(id) : Dali::SharedPtr<Accessible>();
}

uintptr_t GetNativeWindowHandle(const Accessible* accessible)
{
  Dali::Actor actor = accessible ? accessible->GetInternalActor() : Dali::Actor();
  if(!actor)
  {
    return 0u;
  }

  Dali::Window window = Dali::Window::Get(actor);
  if(!window)
  {
    return 0u;
  }

  Dali::Any handle = window.GetNativeHandle();

  return handle.IsType<WinWindowHandle>() ? static_cast<uintptr_t>(Dali::AnyCast<WinWindowHandle>(handle)) : 0u;
}

Accessible* FindWindowAccessible(uintptr_t window)
{
  BridgeUia* bridge = GetBridgeUia();
  if(!bridge || window == 0u)
  {
    return nullptr;
  }

  for(Accessible* candidate : bridge->GetTopLevelWindows())
  {
    if(candidate && GetNativeWindowHandle(candidate) == window)
    {
      return candidate;
    }
  }

  return nullptr;
}

uint32_t GetFocusedAccessibleId()
{
  BridgeUia* bridge = GetBridgeUia();
  return bridge ? bridge->GetFocusedId() : 0u;
}

bool HandleGetObject(uintptr_t window, uintptr_t wParam, intptr_t lParam, intptr_t& result)
{
  if(static_cast<long>(lParam) != static_cast<long>(UiaRootObjectId))
  {
    // Clients that ask for a client area or a menu object are served by the window itself.
    return false;
  }

  BridgeUia* bridge = GetBridgeUia();
  if(!bridge)
  {
    return false;
  }

  bridge->EnsureUp();

  HWND        windowHandle = reinterpret_cast<HWND>(window);
  Accessible* accessible   = FindWindowAccessible(window);
  if(!accessible)
  {
    DALI_LOG_DEBUG_INFO("No accessible is registered for the window that was asked for a provider\n");
    return false;
  }

  ElementProvider* root = ElementProvider::Get(accessible, windowHandle);
  if(!root)
  {
    return false;
  }

  result = static_cast<intptr_t>(UiaReturnRawElementProvider(windowHandle, static_cast<WPARAM>(wParam), static_cast<LPARAM>(lParam), static_cast<IRawElementProviderSimple*>(root)));
  root->Release();

  return true;
}

void HandleWindowDestroyed(uintptr_t window)
{
  // Releases the references UI Automation holds on the providers of this window.
  UiaReturnRawElementProvider(reinterpret_cast<HWND>(window), 0, 0, nullptr);
}

} //namespace DALI_NAMESPACE::Accessibility::Uia

// Dali::Integration::Accessibility::Bridge class implementation

Dali::SharedPtr<Bridge> Bridge::GetCurrentBridge()
{
  static Dali::SharedPtr<Bridge> bridge;

  // Guard the rare case of a call after the bridge destructor ran: a static SharedPtr is
  // not cleared when the static destructors run.
  if(DALI_UNLIKELY(Bridge::IsTerminated()))
  {
    return Dali::SharedPtr<Bridge>();
  }

  if(bridge)
  {
    return bridge;
  }

  if(mAutoInitState == AutoInitState::ENABLED)
  {
    bridge = Dali::Accessibility::Uia::CreateBridge();

    const char* suppressScreenReader = Dali::EnvironmentVariable::GetEnvironmentVariable(DALI_ENV_SUPPRESS_SCREEN_READER);
    if(suppressScreenReader && std::atoi(suppressScreenReader) != 0)
    {
      bridge->SuppressScreenReader(true);
    }

    return bridge;
  }

  return Dali::Accessibility::DummyBridge::GetInstance();
}

void Bridge::DisableAutoInit()
{
  if(Dali::Accessibility::Uia::gInitializedBridge)
  {
    DALI_LOG_ERROR("Bridge::DisableAutoInit() called after bridge auto-initialization");
  }

  mAutoInitState = AutoInitState::DISABLED;
}

void Bridge::EnableAutoInit()
{
  mAutoInitState = AutoInitState::ENABLED;

  if(Dali::Accessibility::Uia::gInitializedBridge)
  {
    return;
  }

  auto bridge = Bridge::GetCurrentBridge();
  if(DALI_LIKELY(bridge))
  {
    bridge->Initialize();
  }
}

std::string Bridge::MakeBusNameForWidget(std::string_view widgetInstanceId, int widgetProcessId)
{
  // Widgets are embedded over AT-SPI only, so there is no name to make up here.
  return std::string{widgetInstanceId};
}
