#ifndef DALI_INTERNAL_ACCESSIBILITY_UIA_TEXT_PROVIDER_H
#define DALI_INTERNAL_ACCESSIBILITY_UIA_TEXT_PROVIDER_H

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
// The accessibility headers have to come before the Win32 ones. @see uia-common.h
#include <dali/devel-api/atspi-interfaces/accessible.h>
#include <dali/devel-api/atspi-interfaces/text.h>
#include <dali/internal/accessibility/bridge/windows/uia-bridge.h>
#include <dali/internal/accessibility/bridge/windows/uia-common.h>

namespace DALI_NAMESPACE::Accessibility::Uia
{
/**
 * @brief Exposes the Text interface of an Accessible as the UI Automation Text pattern.
 *
 * Offsets are the character offsets of the DALi Text interface (Unicode code points).
 * Like the element provider, it refers to the accessible by actor id only.
 */
class TextProvider final : public ComObject,
                           public ITextProvider
{
public:
  /**
   * @brief Creates the text provider of an accessible.
   *
   * @param[in] id The actor id of the accessible
   * @param[in] window The window that hosts it
   * @return The provider, with a reference the caller owns
   */
  static TextProvider* New(uint32_t id, HWND window);

  // IUnknown

  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** object) override;
  ULONG STDMETHODCALLTYPE   AddRef() override;
  ULONG STDMETHODCALLTYPE   Release() override;

  // ITextProvider

  HRESULT STDMETHODCALLTYPE GetSelection(SAFEARRAY** selection) override;
  HRESULT STDMETHODCALLTYPE GetVisibleRanges(SAFEARRAY** ranges) override;
  HRESULT STDMETHODCALLTYPE RangeFromChild(IRawElementProviderSimple* child, ITextRangeProvider** range) override;
  HRESULT STDMETHODCALLTYPE RangeFromPoint(UiaPoint point, ITextRangeProvider** range) override;
  HRESULT STDMETHODCALLTYPE get_DocumentRange(ITextRangeProvider** range) override;
  HRESULT STDMETHODCALLTYPE get_SupportedTextSelection(SupportedTextSelection* selection) override;

private:
  TextProvider(uint32_t id, HWND window);
  ~TextProvider() override = default;

  const uint32_t mId;
  const HWND     mWindow;
};

/**
 * @brief A range of text inside one TextProvider.
 */
class TextRangeProvider final : public ComObject,
                                public ITextRangeProvider
{
public:
  /**
   * @brief Creates a range.
   *
   * @param[in] id The actor id of the accessible that holds the text
   * @param[in] window The window that hosts it
   * @param[in] start The offset of the first character
   * @param[in] end The offset past the last character
   * @return The range, with a reference the caller owns
   */
  static TextRangeProvider* New(uint32_t id, HWND window, int32_t start, int32_t end);

  // IUnknown

  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** object) override;
  ULONG STDMETHODCALLTYPE   AddRef() override;
  ULONG STDMETHODCALLTYPE   Release() override;

  // ITextRangeProvider

  HRESULT STDMETHODCALLTYPE Clone(ITextRangeProvider** clone) override;
  HRESULT STDMETHODCALLTYPE Compare(ITextRangeProvider* range, BOOL* same) override;
  HRESULT STDMETHODCALLTYPE CompareEndpoints(TextPatternRangeEndpoint endpoint, ITextRangeProvider* targetRange, TextPatternRangeEndpoint targetEndpoint, int* compareValue) override;
  HRESULT STDMETHODCALLTYPE ExpandToEnclosingUnit(TextUnit unit) override;
  HRESULT STDMETHODCALLTYPE FindAttribute(TEXTATTRIBUTEID attributeId, VARIANT value, BOOL backward, ITextRangeProvider** found) override;
  HRESULT STDMETHODCALLTYPE FindText(BSTR text, BOOL backward, BOOL ignoreCase, ITextRangeProvider** found) override;
  HRESULT STDMETHODCALLTYPE GetAttributeValue(TEXTATTRIBUTEID attributeId, VARIANT* value) override;
  HRESULT STDMETHODCALLTYPE GetBoundingRectangles(SAFEARRAY** rectangles) override;
  HRESULT STDMETHODCALLTYPE GetEnclosingElement(IRawElementProviderSimple** element) override;
  HRESULT STDMETHODCALLTYPE GetText(int maxLength, BSTR* text) override;
  HRESULT STDMETHODCALLTYPE Move(TextUnit unit, int count, int* moved) override;
  HRESULT STDMETHODCALLTYPE MoveEndpointByUnit(TextPatternRangeEndpoint endpoint, TextUnit unit, int count, int* moved) override;
  HRESULT STDMETHODCALLTYPE MoveEndpointByRange(TextPatternRangeEndpoint endpoint, ITextRangeProvider* targetRange, TextPatternRangeEndpoint targetEndpoint) override;
  HRESULT STDMETHODCALLTYPE Select() override;
  HRESULT STDMETHODCALLTYPE AddToSelection() override;
  HRESULT STDMETHODCALLTYPE RemoveFromSelection() override;
  HRESULT STDMETHODCALLTYPE ScrollIntoView(BOOL alignToTop) override;
  HRESULT STDMETHODCALLTYPE GetChildren(SAFEARRAY** children) override;

private:
  TextRangeProvider(uint32_t id, HWND window, int32_t start, int32_t end);
  ~TextRangeProvider() override = default;

  /**
   * @brief Gets the range behind a client supplied interface.
   *
   * @param[in] range The interface
   * @return The range, or nullptr when it is not a range of the same text
   */
  TextRangeProvider* FromInterface(ITextRangeProvider* range) const;

  const uint32_t mId;
  const HWND     mWindow;
  int32_t        mStart;
  int32_t        mEnd;
};

} //namespace DALI_NAMESPACE::Accessibility::Uia

#endif // DALI_INTERNAL_ACCESSIBILITY_UIA_TEXT_PROVIDER_H
