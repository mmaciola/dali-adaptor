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
#include <dali/internal/accessibility/bridge/windows/uia-element-provider.h>

// EXTERNAL INCLUDES
#include <dali/integration-api/string-utils.h>
#include <dali/public-api/actors/actor.h>
#include <algorithm>
#include <cmath>
#include <mutex>
#include <unordered_map>
#include <vector>

// INTERNAL INCLUDES
#include <dali/devel-api/atspi-interfaces/action.h>
#include <dali/devel-api/atspi-interfaces/editable-text.h>
#include <dali/devel-api/atspi-interfaces/selection.h>
#include <dali/devel-api/atspi-interfaces/text.h>
#include <dali/devel-api/atspi-interfaces/value.h>
#include <dali/internal/accessibility/bridge/windows/uia-bridge.h>
#include <dali/internal/accessibility/bridge/windows/uia-mapping.h>
#include <dali/internal/accessibility/bridge/windows/uia-text-provider.h>

namespace DALI_NAMESPACE::Accessibility::Uia
{
namespace
{
using Dali::Devel::Accessibility::CoordinateType;
using Dali::Integration::Accessibility::RelationType;
using Dali::Integration::Accessibility::Role;
using Dali::Integration::Accessibility::State;

// Provider cache
//
// Looked up on the event thread, but an entry is removed by the provider destructor, which
// runs wherever the client drops its last reference.

std::mutex                                     gProvidersMutex;
std::unordered_map<uint32_t, ElementProvider*> gProviders;

/**
 * @brief Gets the extents of @p accessible in screen coordinates.
 *
 * Accessible::GetExtents(SCREEN) offsets by Window::GetPositionSize(), which on Windows
 * reports the origin of the window frame while the actors are laid out in the client
 * area, so the client origin is resolved here instead.
 */
Dali::Bounds GetScreenExtents(Accessible& accessible, HWND window)
{
  Dali::Bounds extents = accessible.GetExtents(CoordinateType::WINDOW);

  POINT origin{0, 0};
  if(ClientToScreen(window, &origin))
  {
    extents.x += static_cast<float>(origin.x);
    extents.y += static_cast<float>(origin.y);
  }

  return extents;
}

bool Contains(const Dali::Bounds& extents, float x, float y)
{
  return x >= extents.x && x < extents.x + extents.width &&
         y >= extents.y && y < extents.y + extents.height;
}

/**
 * @brief Gets the children of @p accessible that can be published.
 *
 * A child that is not backed by an actor (a proxy of an embedded AT-SPI tree) has no
 * provider and is skipped, so that navigation steps over it instead of ending there.
 */
std::vector<Accessible*> GetPublishedChildren(Accessible& accessible)
{
  std::vector<Accessible*> children = accessible.GetChildren();
  children.erase(std::remove_if(children.begin(), children.end(), [](Accessible* child)
  { return GetAccessibleId(child) == 0u; }),
                 children.end());
  return children;
}

/**
 * @brief Finds the deepest visible descendant of @p accessible under a point.
 *
 * Children are visited back to front, because a DALi actor is drawn on top of the
 * siblings that precede it.
 */
Accessible* HitTest(Accessible& accessible, float x, float y)
{
  std::vector<Accessible*> children = GetPublishedChildren(accessible);

  for(auto iter = children.rbegin(); iter != children.rend(); ++iter)
  {
    Accessible* child = *iter;
    if(!child->GetStates()[State::SHOWING])
    {
      continue;
    }

    if(Contains(child->GetExtents(CoordinateType::WINDOW), x, y))
    {
      Accessible* deeper = HitTest(*child, x, y);
      return deeper ? deeper : child;
    }
  }

  return nullptr;
}

std::string GetWindowTitle(HWND window)
{
  const int length = GetWindowTextLengthW(window);
  if(length <= 0)
  {
    return {};
  }

  std::wstring title(static_cast<size_t>(length) + 1u, 0);
  const int    copied = GetWindowTextW(window, &title[0], length + 1);

  return copied > 0 ? ToUtf8(title.data(), copied) : std::string{};
}

bool IsToggleRole(Role role)
{
  return role == Role::CHECK_BOX || role == Role::TOGGLE_BUTTON || role == Role::SWITCH || role == Role::CHECK_MENU_ITEM;
}

bool IsRadioRole(Role role)
{
  return role == Role::RADIO_BUTTON || role == Role::RADIO_MENU_ITEM;
}

bool IsInvokeRole(Role role)
{
  switch(role)
  {
    case Role::PUSH_BUTTON:
    case Role::PUSH_BUTTON_MENU:
    case Role::MENU_ITEM:
    case Role::LINK:
    case Role::ICON:
    case Role::IMAGE:
    case Role::LIST_ITEM:
    case Role::TREE_ITEM:
    {
      return true;
    }
    default:
    {
      return false;
    }
  }
}

/**
 * @brief Checks whether an element is worth presenting to the user.
 *
 * DALi trees contain many anonymous layout containers. UI Automation keeps them in the raw
 * view but leaves them out of the control view a screen reader walks, as long as they are
 * not control elements.
 */
bool IsControlElement(Accessible& accessible, bool isRoot)
{
  if(isRoot)
  {
    return true;
  }

  // The scene camera and similar helpers are not part of the user interface.
  const Role role = accessible.GetRole();
  if(role == Role::REDUNDANT_OBJECT)
  {
    return false;
  }

  const auto states = accessible.GetStates();
  if(states[State::HIGHLIGHTABLE] || states[State::FOCUSABLE])
  {
    return true;
  }

  switch(role)
  {
    case Role::INVALID:
    case Role::UNKNOWN:
    case Role::FILLER:
    case Role::PANEL:
    {
      return !accessible.GetName().empty();
    }
    default:
    {
      return true;
    }
  }
}

/**
 * @brief Runs the action named @p name, falling back to the first action for "activate".
 *
 * @return True when an action ran
 */
bool DoNamedAction(Accessible& accessible, const std::string& name)
{
  auto action = accessible.GetFeature<Action>();
  if(!action)
  {
    return false;
  }

  const std::size_t count = action->GetActionCount();
  for(std::size_t index = 0u; index < count; ++index)
  {
    if(action->GetActionName(index) == name)
    {
      return action->DoAction(index);
    }
  }

  if(name == "activate")
  {
    for(std::size_t index = 0u; index < count; ++index)
    {
      if(action->GetActionName(index) == "accessibilityActivated")
      {
        return action->DoAction(index);
      }
    }
  }

  return false;
}

bool HasAction(Accessible& accessible, const std::string& name)
{
  auto action = accessible.GetFeature<Action>();
  if(!action)
  {
    return false;
  }

  const std::size_t count = action->GetActionCount();
  for(std::size_t index = 0u; index < count; ++index)
  {
    const std::string actionName = action->GetActionName(index);
    if(actionName == name || (name == "activate" && actionName == "accessibilityActivated"))
    {
      return true;
    }
  }
  return false;
}

ToggleState GetToggleState(Accessible& accessible)
{
  const auto states = accessible.GetStates();
  if(states[State::INDETERMINATE])
  {
    return ToggleState_Indeterminate;
  }
  return (states[State::CHECKED] || states[State::PRESSED]) ? ToggleState_On : ToggleState_Off;
}

ExpandCollapseState GetExpandCollapseState(Accessible& accessible)
{
  const auto states = accessible.GetStates();
  if(!states[State::EXPANDABLE])
  {
    return ExpandCollapseState_LeafNode;
  }
  return states[State::EXPANDED] ? ExpandCollapseState_Expanded : ExpandCollapseState_Collapsed;
}

bool IsItemSelected(Accessible& accessible)
{
  const auto states = accessible.GetStates();
  return states[State::SELECTED] || (IsRadioRole(accessible.GetRole()) && states[State::CHECKED]);
}

/**
 * @brief Gets the value the Value pattern reports.
 *
 * Text is read through the Text interface where there is one, as Accessible::GetValue() is
 * not guaranteed to hold the whole content. A password is never reported.
 */
std::string GetValueString(Accessible& accessible)
{
  if(accessible.GetRole() == Role::PASSWORD_TEXT)
  {
    return {};
  }

  if(auto text = accessible.GetFeature<Text>())
  {
    return text->GetText(0u, text->GetCharacterCount());
  }

  return accessible.GetValue();
}

bool IsValueReadOnly(Accessible& accessible)
{
  const auto states = accessible.GetStates();
  if(!states[State::ENABLED] || states[State::READ_ONLY])
  {
    return true;
  }

  if(accessible.GetFeature<Value>())
  {
    return false;
  }

  return !accessible.GetFeature<EditableText>() || !states[State::EDITABLE];
}

/**
 * @brief Gets the step a range value moves by.
 */
double GetSmallChange(Value& value)
{
  const double increment = value.GetMinimumIncrement();
  if(increment > 0.0)
  {
    return increment;
  }

  const double span = value.GetMaximum() - value.GetMinimum();
  return span > 0.0 ? span / 100.0 : 1.0;
}

/**
 * @brief Gets the accessible whose Selection interface manages @p accessible.
 */
Accessible* GetSelectionContainer(Accessible& accessible)
{
  Accessible* parent = accessible.GetParent();
  return (parent && parent->GetFeature<Selection>()) ? parent : nullptr;
}

/**
 * @brief Gets the index of @p accessible among the children of @p parent.
 */
int GetChildIndex(Accessible& parent, Accessible& accessible)
{
  std::vector<Accessible*> children = parent.GetChildren();
  auto                     iter     = std::find(children.begin(), children.end(), &accessible);
  return iter != children.end() ? static_cast<int>(std::distance(children.begin(), iter)) : -1;
}

/**
 * @brief Gets the provider of @p accessible as a fragment, with a reference the caller owns.
 */
IRawElementProviderFragment* MakeFragment(Accessible* accessible, HWND window)
{
  return static_cast<IRawElementProviderFragment*>(ElementProvider::Get(accessible, window));
}

} // unnamed namespace

// Cache

ElementProvider* ElementProvider::Get(Accessible* accessible, HWND window)
{
  const uint32_t id = GetAccessibleId(accessible);
  if(id == 0u)
  {
    return nullptr;
  }

  if(!window)
  {
    window = reinterpret_cast<HWND>(GetNativeWindowHandle(accessible));
    if(!window)
    {
      return nullptr;
    }
  }

  const bool isRoot = accessible->IsOnRootLevel();

  std::lock_guard<std::mutex> lock(gProvidersMutex);

  auto iter = gProviders.find(id);
  if(iter != gProviders.end())
  {
    ElementProvider* cached = iter->second;
    if(cached->mWindow == window && cached->mIsRoot == isRoot && cached->TryAddRef())
    {
      return cached;
    }
  }

  // The new provider's initial reference is handed to the caller; the cache does not own.
  auto* provider  = new ElementProvider(id, window, isRoot);
  gProviders[id] = provider;
  return provider;
}

void ElementProvider::Disconnect(uint32_t id)
{
  ElementProvider* provider = nullptr;
  {
    std::lock_guard<std::mutex> lock(gProvidersMutex);

    auto iter = gProviders.find(id);
    if(iter == gProviders.end())
    {
      return;
    }

    if(iter->second->TryAddRef())
    {
      provider = iter->second;
    }
    gProviders.erase(iter);
  }

  if(provider)
  {
    UiaDisconnectProvider(static_cast<IRawElementProviderSimple*>(provider));
    provider->Release();
  }
}

void ElementProvider::DisconnectAll()
{
  {
    std::lock_guard<std::mutex> lock(gProvidersMutex);
    gProviders.clear();
  }
  UiaDisconnectAllProviders();
}

ElementProvider::ElementProvider(uint32_t id, HWND window, bool isRoot)
: mId(id),
  mWindow(window),
  mIsRoot(isRoot)
{
}

ElementProvider::~ElementProvider()
{
  std::lock_guard<std::mutex> lock(gProvidersMutex);

  auto iter = gProviders.find(mId);
  if(iter != gProviders.end() && iter->second == this)
  {
    gProviders.erase(iter);
  }
}

HRESULT ElementProvider::WithAccessible(std::function<HRESULT(Accessible&)> function)
{
  return RunOnEventThread(mWindow, [this, &function]() -> HRESULT
  {
    auto accessible = GetAccessibleById(mId);
    if(!accessible)
    {
      return ELEMENT_NOT_AVAILABLE;
    }
    return function(*accessible);
  });
}

bool ElementProvider::SupportsPattern(Accessible& accessible, PATTERNID patternId) const
{
  const Role role   = accessible.GetRole();
  const auto states = accessible.GetStates();

  switch(patternId)
  {
    case UIA_InvokePatternId:
    {
      // Toggles, radio buttons and expanders are operated through their own patterns.
      if(IsToggleRole(role) || IsRadioRole(role) || states[State::CHECKABLE] || states[State::EXPANDABLE])
      {
        return false;
      }
      return HasAction(accessible, "activate") && (IsInvokeRole(role) || states[State::FOCUSABLE]);
    }

    case UIA_TogglePatternId:
    {
      return !IsRadioRole(role) && (IsToggleRole(role) || states[State::CHECKABLE]);
    }

    case UIA_ValuePatternId:
    {
      if(accessible.GetFeature<Value>())
      {
        return false;
      }
      return accessible.GetFeature<EditableText>() || IsEditableTextRole(role) || role == Role::COMBO_BOX;
    }

    case UIA_RangeValuePatternId:
    {
      return static_cast<bool>(accessible.GetFeature<Value>());
    }

    case UIA_ExpandCollapsePatternId:
    {
      return states[State::EXPANDABLE];
    }

    case UIA_SelectionItemPatternId:
    {
      return IsRadioRole(role) || states[State::SELECTABLE] || GetSelectionContainer(accessible) != nullptr;
    }

    case UIA_SelectionPatternId:
    {
      return static_cast<bool>(accessible.GetFeature<Selection>());
    }

    case UIA_TextPatternId:
    {
      return static_cast<bool>(accessible.GetFeature<Text>());
    }

    default:
    {
      return false;
    }
  }
}

// IUnknown

HRESULT STDMETHODCALLTYPE ElementProvider::QueryInterface(REFIID iid, void** object)
{
  if(!object)
  {
    return E_POINTER;
  }

  *object = nullptr;
  if(iid == IID_IUnknown || iid == IID_IRawElementProviderSimple)
  {
    *object = static_cast<IRawElementProviderSimple*>(this);
  }
  else if(iid == IID_IRawElementProviderFragment)
  {
    *object = static_cast<IRawElementProviderFragment*>(this);
  }
  else if(iid == IID_IRawElementProviderFragmentRoot && mIsRoot)
  {
    *object = static_cast<IRawElementProviderFragmentRoot*>(this);
  }
  else if(iid == IID_IInvokeProvider)
  {
    *object = static_cast<IInvokeProvider*>(this);
  }
  else if(iid == IID_IToggleProvider)
  {
    *object = static_cast<IToggleProvider*>(this);
  }
  else if(iid == IID_IValueProvider)
  {
    *object = static_cast<IValueProvider*>(this);
  }
  else if(iid == IID_IRangeValueProvider)
  {
    *object = static_cast<IRangeValueProvider*>(this);
  }
  else if(iid == IID_IExpandCollapseProvider)
  {
    *object = static_cast<IExpandCollapseProvider*>(this);
  }
  else if(iid == IID_ISelectionItemProvider)
  {
    *object = static_cast<ISelectionItemProvider*>(this);
  }
  else if(iid == IID_ISelectionProvider)
  {
    *object = static_cast<ISelectionProvider*>(this);
  }
  else
  {
    return E_NOINTERFACE;
  }

  AddRef();
  return S_OK;
}

ULONG STDMETHODCALLTYPE ElementProvider::AddRef()
{
  return InternalAddRef();
}

ULONG STDMETHODCALLTYPE ElementProvider::Release()
{
  return InternalRelease();
}

// IRawElementProviderSimple

HRESULT STDMETHODCALLTYPE ElementProvider::get_ProviderOptions(ProviderOptions* options)
{
  if(!options)
  {
    return E_POINTER;
  }

  // The providers marshal themselves to the event thread, so UI Automation must not be
  // asked to do any threading on their behalf.
  *options = ProviderOptions_ServerSideProvider;
  return S_OK;
}

HRESULT STDMETHODCALLTYPE ElementProvider::GetPatternProvider(PATTERNID patternId, IUnknown** provider)
{
  if(!provider)
  {
    return E_POINTER;
  }

  *provider = nullptr;

  return WithAccessible([this, patternId, provider](Accessible& accessible) -> HRESULT
  {
    if(!SupportsPattern(accessible, patternId))
    {
      return S_OK;
    }

    if(patternId == UIA_TextPatternId)
    {
      *provider = static_cast<ITextProvider*>(TextProvider::New(mId, mWindow));
      return S_OK;
    }

    // Every other pattern is implemented by the provider itself.
    switch(patternId)
    {
      case UIA_InvokePatternId:
        *provider = static_cast<IInvokeProvider*>(this);
        break;
      case UIA_TogglePatternId:
        *provider = static_cast<IToggleProvider*>(this);
        break;
      case UIA_ValuePatternId:
        *provider = static_cast<IValueProvider*>(this);
        break;
      case UIA_RangeValuePatternId:
        *provider = static_cast<IRangeValueProvider*>(this);
        break;
      case UIA_ExpandCollapsePatternId:
        *provider = static_cast<IExpandCollapseProvider*>(this);
        break;
      case UIA_SelectionItemPatternId:
        *provider = static_cast<ISelectionItemProvider*>(this);
        break;
      case UIA_SelectionPatternId:
        *provider = static_cast<ISelectionProvider*>(this);
        break;
      default:
        return S_OK;
    }

    AddRef();
    return S_OK;
  });
}

HRESULT ElementProvider::GetPropertyValueOnEventThread(Accessible& accessible, PROPERTYID propertyId, VARIANT* value)
{
  VariantInit(value);

  const Role role = accessible.GetRole();

  switch(propertyId)
  {
    case UIA_NamePropertyId:
    {
      // The root layer is named after the window it fills, which the user knows by title.
      std::string name = mIsRoot ? GetWindowTitle(mWindow) : std::string{};
      if(name.empty())
      {
        name = accessible.GetName();
      }
      return MakeVariantString(name, value);
    }

    case UIA_FullDescriptionPropertyId:
    case UIA_HelpTextPropertyId:
    {
      return MakeVariantString(accessible.GetDescription(), value);
    }

    case UIA_ControlTypePropertyId:
    {
      MakeVariantInt(static_cast<int>(mIsRoot ? UIA_PaneControlTypeId : GetControlType(role)), value);
      return S_OK;
    }

    case UIA_LocalizedControlTypePropertyId:
    {
      std::string localized = GetLocalizedControlType(role);
      if(localized.empty() && !mIsRoot && GetControlType(role) == UIA_CustomControlTypeId)
      {
        localized = accessible.GetLocalizedRoleName();
      }
      return MakeVariantString(localized, value);
    }

    case UIA_ClassNamePropertyId:
    {
      return MakeVariantString(accessible.GetRoleName(), value);
    }

    case UIA_AutomationIdPropertyId:
    {
      Dali::Actor actor = accessible.GetInternalActor();
      return MakeVariantString(actor ? Dali::Integration::ToStdString(actor.GetProperty<Dali::String>(Dali::Actor::Property::NAME)) : std::string{}, value);
    }

    case UIA_FrameworkIdPropertyId:
    case UIA_ProviderDescriptionPropertyId:
    {
      return MakeVariantString("DALi", value);
    }

    case UIA_IsControlElementPropertyId:
    case UIA_IsContentElementPropertyId:
    {
      MakeVariantBool(IsControlElement(accessible, mIsRoot), value);
      return S_OK;
    }

    case UIA_IsPasswordPropertyId:
    {
      MakeVariantBool(role == Role::PASSWORD_TEXT, value);
      return S_OK;
    }

    case UIA_IsEnabledPropertyId:
    {
      const auto states = accessible.GetStates();
      MakeVariantBool(states[State::ENABLED] && states[State::SENSITIVE], value);
      return S_OK;
    }

    case UIA_IsKeyboardFocusablePropertyId:
    {
      MakeVariantBool(accessible.GetStates()[State::FOCUSABLE], value);
      return S_OK;
    }

    case UIA_HasKeyboardFocusPropertyId:
    {
      MakeVariantBool(GetFocusedAccessibleId() == mId || accessible.GetStates()[State::FOCUSED], value);
      return S_OK;
    }

    case UIA_IsOffscreenPropertyId:
    {
      MakeVariantBool(!accessible.GetStates()[State::SHOWING], value);
      return S_OK;
    }

    case UIA_IsRequiredForFormPropertyId:
    {
      MakeVariantBool(accessible.GetStates()[State::REQUIRED], value);
      return S_OK;
    }

    case UIA_OrientationPropertyId:
    {
      const auto states = accessible.GetStates();
      MakeVariantInt(states[State::HORIZONTAL] ? OrientationType_Horizontal : (states[State::VERTICAL] ? OrientationType_Vertical : OrientationType_None), value);
      return S_OK;
    }

#ifdef UIA_IsDialogPropertyId
    case UIA_IsDialogPropertyId:
    {
      MakeVariantBool(role == Role::DIALOG || role == Role::ALERT, value);
      return S_OK;
    }
#endif

    case UIA_LabeledByPropertyId:
    {
      for(auto& relation : accessible.GetRelationSet())
      {
        if(relation.mRelationType == RelationType::LABELLED_BY && !relation.mTargets.empty())
        {
          MakeVariantUnknown(static_cast<IRawElementProviderSimple*>(ElementProvider::Get(relation.mTargets.front(), mWindow)), value);
          break;
        }
      }
      return S_OK;
    }

    // Pattern properties, answered here so that property change events can carry them.

    case UIA_ToggleToggleStatePropertyId:
    {
      if(SupportsPattern(accessible, UIA_TogglePatternId))
      {
        MakeVariantInt(GetToggleState(accessible), value);
      }
      return S_OK;
    }

    case UIA_ExpandCollapseExpandCollapseStatePropertyId:
    {
      if(SupportsPattern(accessible, UIA_ExpandCollapsePatternId))
      {
        MakeVariantInt(GetExpandCollapseState(accessible), value);
      }
      return S_OK;
    }

    case UIA_SelectionItemIsSelectedPropertyId:
    {
      if(SupportsPattern(accessible, UIA_SelectionItemPatternId))
      {
        MakeVariantBool(IsItemSelected(accessible), value);
      }
      return S_OK;
    }

    case UIA_ValueValuePropertyId:
    {
      if(SupportsPattern(accessible, UIA_ValuePatternId))
      {
        return MakeVariantString(GetValueString(accessible), value);
      }
      return S_OK;
    }

    case UIA_RangeValueValuePropertyId:
    {
      if(auto rangeValue = accessible.GetFeature<Value>())
      {
        MakeVariantDouble(rangeValue->GetCurrent(), value);
      }
      return S_OK;
    }

    default:
    {
      // VT_EMPTY tells UI Automation that the property is not supported, so that it
      // falls back to its own default rather than reporting a blank value.
      return S_OK;
    }
  }
}

HRESULT STDMETHODCALLTYPE ElementProvider::GetPropertyValue(PROPERTYID propertyId, VARIANT* value)
{
  if(!value)
  {
    return E_POINTER;
  }

  VariantInit(value);

  return WithAccessible([this, propertyId, value](Accessible& accessible)
  { return GetPropertyValueOnEventThread(accessible, propertyId, value); });
}

HRESULT STDMETHODCALLTYPE ElementProvider::get_HostRawElementProvider(IRawElementProviderSimple** provider)
{
  if(!provider)
  {
    return E_POINTER;
  }

  *provider = nullptr;

  // Only the fragment root is backed by a window; the fragments below it are drawn by
  // DALi and have no window of their own.
  if(!mIsRoot)
  {
    return S_OK;
  }

  return UiaHostProviderFromHwnd(mWindow, provider);
}

// IRawElementProviderFragment

HRESULT STDMETHODCALLTYPE ElementProvider::Navigate(NavigateDirection direction, IRawElementProviderFragment** provider)
{
  if(!provider)
  {
    return E_POINTER;
  }

  *provider = nullptr;

  return WithAccessible([this, direction, provider](Accessible& accessible) -> HRESULT
  {
    Accessible* target = nullptr;

    switch(direction)
    {
      case NavigateDirection_Parent:
      {
        // Whatever sits above a fragment root is reached through the host provider.
        if(!mIsRoot)
        {
          target = accessible.GetParent();
        }
        break;
      }

      case NavigateDirection_FirstChild:
      case NavigateDirection_LastChild:
      {
        std::vector<Accessible*> children = GetPublishedChildren(accessible);
        if(!children.empty())
        {
          target = direction == NavigateDirection_FirstChild ? children.front() : children.back();
        }
        break;
      }

      case NavigateDirection_NextSibling:
      case NavigateDirection_PreviousSibling:
      {
        Accessible* parent = mIsRoot ? nullptr : accessible.GetParent();
        if(!parent)
        {
          break;
        }

        std::vector<Accessible*> siblings = GetPublishedChildren(*parent);
        auto                     self     = std::find(siblings.begin(), siblings.end(), &accessible);
        if(self == siblings.end())
        {
          break;
        }

        if(direction == NavigateDirection_NextSibling)
        {
          if(std::next(self) != siblings.end())
          {
            target = *std::next(self);
          }
        }
        else if(self != siblings.begin())
        {
          target = *std::prev(self);
        }
        break;
      }

      default:
      {
        break;
      }
    }

    if(target)
    {
      *provider = MakeFragment(target, mWindow);
    }

    return S_OK;
  });
}

HRESULT STDMETHODCALLTYPE ElementProvider::GetRuntimeId(SAFEARRAY** runtimeId)
{
  if(!runtimeId)
  {
    return E_POINTER;
  }

  *runtimeId = nullptr;

  // A fragment root is identified by its window, which UI Automation already knows.
  if(mIsRoot)
  {
    return S_OK;
  }

  // UiaAppendRuntimeId asks UI Automation to prepend the runtime id of the fragment root,
  // which makes the actor id unique across windows and processes.
  const int identifier[] = {UiaAppendRuntimeId, static_cast<int>(mId)};

  return MakeRuntimeId(identifier, 2, runtimeId);
}

HRESULT STDMETHODCALLTYPE ElementProvider::get_BoundingRectangle(UiaRect* rectangle)
{
  if(!rectangle)
  {
    return E_POINTER;
  }

  *rectangle = UiaRect{0.0, 0.0, 0.0, 0.0};

  // The fragment root takes the bounds of its window from the host provider.
  if(mIsRoot)
  {
    return S_OK;
  }

  return WithAccessible([this, rectangle](Accessible& accessible) -> HRESULT
  {
    if(!accessible.GetStates()[State::SHOWING])
    {
      return S_OK;
    }

    const Dali::Bounds extents = GetScreenExtents(accessible, mWindow);

    rectangle->left   = static_cast<double>(extents.x);
    rectangle->top    = static_cast<double>(extents.y);
    rectangle->width  = static_cast<double>(extents.width);
    rectangle->height = static_cast<double>(extents.height);

    return S_OK;
  });
}

HRESULT STDMETHODCALLTYPE ElementProvider::GetEmbeddedFragmentRoots(SAFEARRAY** roots)
{
  if(!roots)
  {
    return E_POINTER;
  }

  // DALi does not host foreign fragment roots inside its scene.
  *roots = nullptr;
  return S_OK;
}

HRESULT STDMETHODCALLTYPE ElementProvider::SetFocus()
{
  return WithAccessible([](Accessible& accessible) -> HRESULT
  {
    accessible.GrabFocus();
    return S_OK;
  });
}

HRESULT STDMETHODCALLTYPE ElementProvider::get_FragmentRoot(IRawElementProviderFragmentRoot** root)
{
  if(!root)
  {
    return E_POINTER;
  }

  *root = nullptr;

  if(mIsRoot)
  {
    return QueryInterface(IID_IRawElementProviderFragmentRoot, reinterpret_cast<void**>(root));
  }

  return RunOnEventThread(mWindow, [this, root]() -> HRESULT
  {
    Accessible* accessible = FindWindowAccessible(reinterpret_cast<uintptr_t>(mWindow));
    if(!accessible)
    {
      return ELEMENT_NOT_AVAILABLE;
    }

    ElementProvider* provider = ElementProvider::Get(accessible, mWindow);
    if(!provider || !provider->mIsRoot)
    {
      if(provider)
      {
        provider->Release();
      }
      return ELEMENT_NOT_AVAILABLE;
    }

    *root = static_cast<IRawElementProviderFragmentRoot*>(provider);
    return S_OK;
  });
}

// IRawElementProviderFragmentRoot

HRESULT STDMETHODCALLTYPE ElementProvider::ElementProviderFromPoint(double x, double y, IRawElementProviderFragment** provider)
{
  if(!provider)
  {
    return E_POINTER;
  }

  *provider = nullptr;

  return WithAccessible([this, x, y, provider](Accessible& accessible) -> HRESULT
  {
    POINT origin{0, 0};
    if(!ClientToScreen(mWindow, &origin))
    {
      return ELEMENT_NOT_AVAILABLE;
    }

    const float windowX = static_cast<float>(x) - static_cast<float>(origin.x);
    const float windowY = static_cast<float>(y) - static_cast<float>(origin.y);

    if(Accessible* target = HitTest(accessible, windowX, windowY))
    {
      *provider = MakeFragment(target, mWindow);
    }

    if(!*provider)
    {
      // The point belongs to the fragment root itself.
      *provider = static_cast<IRawElementProviderFragment*>(this);
      AddRef();
    }

    return S_OK;
  });
}

HRESULT STDMETHODCALLTYPE ElementProvider::GetFocus(IRawElementProviderFragment** provider)
{
  if(!provider)
  {
    return E_POINTER;
  }

  *provider = nullptr;

  return RunOnEventThread(mWindow, [this, provider]() -> HRESULT
  {
    const uint32_t focusedId = GetFocusedAccessibleId();
    if(focusedId == 0u || focusedId == mId)
    {
      // Nothing inside the window has the focus, or the window itself has it.
      return S_OK;
    }

    auto focused = GetAccessibleById(focusedId);
    if(focused && GetNativeWindowHandle(focused.Get()) == reinterpret_cast<uintptr_t>(mWindow))
    {
      *provider = MakeFragment(focused.Get(), mWindow);
    }
    return S_OK;
  });
}

// IInvokeProvider

HRESULT STDMETHODCALLTYPE ElementProvider::Invoke()
{
  return WithAccessible([](Accessible& accessible) -> HRESULT
  {
    const auto states = accessible.GetStates();
    if(!states[State::ENABLED] || !states[State::SENSITIVE])
    {
      return static_cast<HRESULT>(UIA_E_ELEMENTNOTENABLED);
    }
    return DoNamedAction(accessible, "activate") ? S_OK : INVALID_OPERATION;
  });
}

// IToggleProvider

HRESULT STDMETHODCALLTYPE ElementProvider::Toggle()
{
  return WithAccessible([](Accessible& accessible) -> HRESULT
  {
    const auto states = accessible.GetStates();
    if(!states[State::ENABLED] || !states[State::SENSITIVE])
    {
      return static_cast<HRESULT>(UIA_E_ELEMENTNOTENABLED);
    }
    return DoNamedAction(accessible, "activate") ? S_OK : INVALID_OPERATION;
  });
}

HRESULT STDMETHODCALLTYPE ElementProvider::get_ToggleState(ToggleState* state)
{
  if(!state)
  {
    return E_POINTER;
  }

  *state = ToggleState_Off;
  return WithAccessible([state](Accessible& accessible) -> HRESULT
  {
    *state = GetToggleState(accessible);
    return S_OK;
  });
}

// IValueProvider

HRESULT STDMETHODCALLTYPE ElementProvider::SetValue(LPCWSTR value)
{
  if(!value)
  {
    return E_INVALIDARG;
  }

  std::string utf8 = ToUtf8(value, -1);

  return WithAccessible([&utf8](Accessible& accessible) -> HRESULT
  {
    if(IsValueReadOnly(accessible))
    {
      return static_cast<HRESULT>(UIA_E_ELEMENTNOTENABLED);
    }

    auto editable = accessible.GetFeature<EditableText>();
    if(!editable)
    {
      return INVALID_OPERATION;
    }
    return editable->SetTextContents(utf8) ? S_OK : INVALID_OPERATION;
  });
}

HRESULT STDMETHODCALLTYPE ElementProvider::get_Value(BSTR* value)
{
  if(!value)
  {
    return E_POINTER;
  }

  *value = nullptr;
  return WithAccessible([value](Accessible& accessible) -> HRESULT
  {
    const std::string text = GetValueString(accessible);

    // An empty value is still a value: UI Automation expects a BSTR here.
    *value = text.empty() ? SysAllocString(L"") : MakeBstr(text);
    return *value ? S_OK : E_OUTOFMEMORY;
  });
}

HRESULT STDMETHODCALLTYPE ElementProvider::get_IsReadOnly(BOOL* readOnly)
{
  if(!readOnly)
  {
    return E_POINTER;
  }

  *readOnly = TRUE;
  return WithAccessible([readOnly](Accessible& accessible) -> HRESULT
  {
    *readOnly = IsValueReadOnly(accessible) ? TRUE : FALSE;
    return S_OK;
  });
}

// IRangeValueProvider

HRESULT STDMETHODCALLTYPE ElementProvider::SetValue(double value)
{
  return WithAccessible([value](Accessible& accessible) -> HRESULT
  {
    auto rangeValue = accessible.GetFeature<Value>();
    if(!rangeValue)
    {
      return INVALID_OPERATION;
    }
    if(IsValueReadOnly(accessible))
    {
      return static_cast<HRESULT>(UIA_E_ELEMENTNOTENABLED);
    }
    if(value < rangeValue->GetMinimum() || value > rangeValue->GetMaximum())
    {
      return E_INVALIDARG;
    }
    return rangeValue->SetCurrent(value) ? S_OK : INVALID_OPERATION;
  });
}

namespace
{
/**
 * @brief Reads one number of the RangeValue pattern.
 */
HRESULT GetRangeNumber(ElementProvider& provider, double* result, double (*read)(Value&))
{
  if(!result)
  {
    return E_POINTER;
  }

  *result = 0.0;
  return RunOnEventThread(provider.GetWindow(), [&provider, result, read]() -> HRESULT
  {
    auto accessible = GetAccessibleById(provider.GetId());
    if(!accessible)
    {
      return ELEMENT_NOT_AVAILABLE;
    }

    auto rangeValue = accessible->GetFeature<Value>();
    if(!rangeValue)
    {
      return INVALID_OPERATION;
    }

    *result = read(*rangeValue);
    return S_OK;
  });
}
} // unnamed namespace

HRESULT STDMETHODCALLTYPE ElementProvider::get_Value(double* value)
{
  return GetRangeNumber(*this, value, [](Value& rangeValue)
  { return rangeValue.GetCurrent(); });
}

HRESULT STDMETHODCALLTYPE ElementProvider::get_Maximum(double* value)
{
  return GetRangeNumber(*this, value, [](Value& rangeValue)
  { return rangeValue.GetMaximum(); });
}

HRESULT STDMETHODCALLTYPE ElementProvider::get_Minimum(double* value)
{
  return GetRangeNumber(*this, value, [](Value& rangeValue)
  { return rangeValue.GetMinimum(); });
}

HRESULT STDMETHODCALLTYPE ElementProvider::get_LargeChange(double* value)
{
  return GetRangeNumber(*this, value, [](Value& rangeValue)
  { return std::min(GetSmallChange(rangeValue) * 10.0, std::max(rangeValue.GetMaximum() - rangeValue.GetMinimum(), 0.0)); });
}

HRESULT STDMETHODCALLTYPE ElementProvider::get_SmallChange(double* value)
{
  return GetRangeNumber(*this, value, [](Value& rangeValue)
  { return GetSmallChange(rangeValue); });
}

// IExpandCollapseProvider

HRESULT STDMETHODCALLTYPE ElementProvider::Expand()
{
  return WithAccessible([](Accessible& accessible) -> HRESULT
  {
    const ExpandCollapseState state = GetExpandCollapseState(accessible);
    if(state == ExpandCollapseState_LeafNode)
    {
      return INVALID_OPERATION;
    }
    if(state == ExpandCollapseState_Expanded)
    {
      return S_OK;
    }
    return (DoNamedAction(accessible, "expand") || DoNamedAction(accessible, "activate")) ? S_OK : INVALID_OPERATION;
  });
}

HRESULT STDMETHODCALLTYPE ElementProvider::Collapse()
{
  return WithAccessible([](Accessible& accessible) -> HRESULT
  {
    const ExpandCollapseState state = GetExpandCollapseState(accessible);
    if(state == ExpandCollapseState_LeafNode)
    {
      return INVALID_OPERATION;
    }
    if(state == ExpandCollapseState_Collapsed)
    {
      return S_OK;
    }
    return (DoNamedAction(accessible, "collapse") || DoNamedAction(accessible, "activate")) ? S_OK : INVALID_OPERATION;
  });
}

HRESULT STDMETHODCALLTYPE ElementProvider::get_ExpandCollapseState(ExpandCollapseState* state)
{
  if(!state)
  {
    return E_POINTER;
  }

  *state = ExpandCollapseState_LeafNode;
  return WithAccessible([state](Accessible& accessible) -> HRESULT
  {
    *state = GetExpandCollapseState(accessible);
    return S_OK;
  });
}

// ISelectionItemProvider

HRESULT STDMETHODCALLTYPE ElementProvider::Select()
{
  return WithAccessible([](Accessible& accessible) -> HRESULT
  {
    if(Accessible* container = GetSelectionContainer(accessible))
    {
      auto      selection = container->GetFeature<Selection>();
      const int index     = GetChildIndex(*container, accessible);
      if(index >= 0)
      {
        selection->ClearSelection();
        return selection->SelectChild(index) ? S_OK : INVALID_OPERATION;
      }
    }

    if(IsItemSelected(accessible))
    {
      return S_OK;
    }
    return DoNamedAction(accessible, "activate") ? S_OK : INVALID_OPERATION;
  });
}

HRESULT STDMETHODCALLTYPE ElementProvider::AddToSelection()
{
  return WithAccessible([](Accessible& accessible) -> HRESULT
  {
    if(IsItemSelected(accessible))
    {
      return S_OK;
    }

    Accessible* container = GetSelectionContainer(accessible);
    if(!container)
    {
      return INVALID_OPERATION;
    }

    const int index = GetChildIndex(*container, accessible);
    return (index >= 0 && container->GetFeature<Selection>()->SelectChild(index)) ? S_OK : INVALID_OPERATION;
  });
}

HRESULT STDMETHODCALLTYPE ElementProvider::RemoveFromSelection()
{
  return WithAccessible([](Accessible& accessible) -> HRESULT
  {
    if(!IsItemSelected(accessible))
    {
      return S_OK;
    }

    Accessible* container = GetSelectionContainer(accessible);
    if(!container)
    {
      return INVALID_OPERATION;
    }

    const int index = GetChildIndex(*container, accessible);
    return (index >= 0 && container->GetFeature<Selection>()->DeselectChild(index)) ? S_OK : INVALID_OPERATION;
  });
}

HRESULT STDMETHODCALLTYPE ElementProvider::get_IsSelected(BOOL* selected)
{
  if(!selected)
  {
    return E_POINTER;
  }

  *selected = FALSE;
  return WithAccessible([selected](Accessible& accessible) -> HRESULT
  {
    *selected = IsItemSelected(accessible) ? TRUE : FALSE;
    return S_OK;
  });
}

HRESULT STDMETHODCALLTYPE ElementProvider::get_SelectionContainer(IRawElementProviderSimple** container)
{
  if(!container)
  {
    return E_POINTER;
  }

  *container = nullptr;
  return WithAccessible([this, container](Accessible& accessible) -> HRESULT
  {
    if(Accessible* parent = GetSelectionContainer(accessible))
    {
      *container = static_cast<IRawElementProviderSimple*>(ElementProvider::Get(parent, mWindow));
    }
    return S_OK;
  });
}

// ISelectionProvider

HRESULT STDMETHODCALLTYPE ElementProvider::GetSelection(SAFEARRAY** selection)
{
  if(!selection)
  {
    return E_POINTER;
  }

  *selection = nullptr;
  return WithAccessible([this, selection](Accessible& accessible) -> HRESULT
  {
    std::vector<IUnknown*> selected;
    if(auto feature = accessible.GetFeature<Selection>())
    {
      const int count = feature->GetSelectedChildrenCount();
      for(int index = 0; index < count; ++index)
      {
        selected.push_back(static_cast<IRawElementProviderSimple*>(ElementProvider::Get(feature->GetSelectedChild(index), mWindow)));
      }
    }
    return MakeUnknownArray(selected, selection);
  });
}

HRESULT STDMETHODCALLTYPE ElementProvider::get_CanSelectMultiple(BOOL* canSelectMultiple)
{
  if(!canSelectMultiple)
  {
    return E_POINTER;
  }

  *canSelectMultiple = FALSE;
  return WithAccessible([canSelectMultiple](Accessible& accessible) -> HRESULT
  {
    *canSelectMultiple = accessible.GetStates()[State::MULTI_SELECTABLE] ? TRUE : FALSE;
    return S_OK;
  });
}

HRESULT STDMETHODCALLTYPE ElementProvider::get_IsSelectionRequired(BOOL* selectionRequired)
{
  if(!selectionRequired)
  {
    return E_POINTER;
  }

  // DALi has no notion of a selection that must not become empty.
  *selectionRequired = FALSE;
  return S_OK;
}

} //namespace DALI_NAMESPACE::Accessibility::Uia
