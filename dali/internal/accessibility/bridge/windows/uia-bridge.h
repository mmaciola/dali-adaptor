#ifndef DALI_INTERNAL_ACCESSIBILITY_UIA_BRIDGE_H
#define DALI_INTERNAL_ACCESSIBILITY_UIA_BRIDGE_H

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
#include <dali/public-api/common/shared-ptr.h>
#include <cstdint>

// INTERNAL INCLUDES
#include <dali/devel-api/atspi-interfaces/accessible.h>
#include <dali/internal/accessibility/bridge/windows/uia-accessibility.h>

/*
 * Services of the UI Automation bridge used by the providers.
 *
 * Providers never hold on to an Accessible: they keep the id of the actor it describes and
 * resolve it through the bridge on the event thread. An actor id is a plain integer, so a
 * provider can be released on any RPC thread, and an id whose actor is gone simply stops
 * resolving.
 *
 * Every function here must be called on the event thread.
 */
namespace DALI_NAMESPACE::Accessibility::Uia
{
/**
 * @brief Gets the id that identifies @p accessible in the bridge.
 *
 * @param[in] accessible The accessible, may be null
 * @return The actor id, or 0 when the accessible is not backed by an actor
 */
uint32_t GetAccessibleId(const Accessible* accessible);

/**
 * @brief Resolves an id returned by GetAccessibleId().
 *
 * @param[in] id The actor id
 * @return The accessible, or an empty pointer when it no longer exists
 */
Dali::SharedPtr<Accessible> GetAccessibleById(uint32_t id);

/**
 * @brief Gets the native handle of the window @p accessible is shown in.
 *
 * @param[in] accessible The accessible, may be null
 * @return The HWND as an integer, or 0 when it is not on a window
 */
uintptr_t GetNativeWindowHandle(const Accessible* accessible);

/**
 * @brief Finds the top level accessible that belongs to a window.
 *
 * The bridge keeps the accessibles registered by Window::OnAccessibilityEnabled(), each of
 * which is the root layer of one DALi window.
 *
 * @param[in] window The HWND to look up
 * @return The top level accessible of that window, or null when it registered none
 */
Accessible* FindWindowAccessible(uintptr_t window);

/**
 * @brief Gets the accessible that currently has the keyboard focus.
 *
 * @return Its id, or 0 when nothing is focused
 */
uint32_t GetFocusedAccessibleId();

} //namespace DALI_NAMESPACE::Accessibility::Uia

#endif // DALI_INTERNAL_ACCESSIBILITY_UIA_BRIDGE_H
