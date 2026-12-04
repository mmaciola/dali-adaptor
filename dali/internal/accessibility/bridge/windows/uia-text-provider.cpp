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
#include <dali/internal/accessibility/bridge/windows/uia-text-provider.h>

// EXTERNAL INCLUDES
#include <algorithm>
#include <cwctype>
#include <string>

// INTERNAL INCLUDES
#include <dali/devel-api/atspi-interfaces/text.h>
#include <dali/internal/accessibility/bridge/windows/uia-bridge.h>
#include <dali/internal/accessibility/bridge/windows/uia-element-provider.h>

namespace DALI_NAMESPACE::Accessibility::Uia
{
namespace
{
using Dali::Devel::Accessibility::CoordinateType;
using Dali::Integration::Accessibility::State;

/**
 * @brief Identifies a TextRangeProvider behind an ITextRangeProvider a client hands back.
 */
const IID IID_DaliTextRange = {0x6f1d3c2a, 0x8b4e, 0x4f61, {0x9a, 0x37, 0x52, 0x0c, 0x1e, 0x7d, 0x44, 0xb9}};

/**
 * @brief Upper limit of characters RangeFromPoint() measures one by one.
 */
constexpr int32_t MAX_HIT_TEST_CHARACTERS = 4096;

std::u32string DecodeUtf8(const std::string& utf8)
{
  std::u32string result;
  result.reserve(utf8.size());

  for(size_t index = 0u; index < utf8.size();)
  {
    const unsigned char lead   = static_cast<unsigned char>(utf8[index]);
    char32_t            code   = 0;
    size_t              length = 1u;

    if(lead < 0x80u)
    {
      code = lead;
    }
    else if((lead >> 5) == 0x6u)
    {
      code   = lead & 0x1Fu;
      length = 2u;
    }
    else if((lead >> 4) == 0xEu)
    {
      code   = lead & 0x0Fu;
      length = 3u;
    }
    else if((lead >> 3) == 0x1Eu)
    {
      code   = lead & 0x07u;
      length = 4u;
    }
    else
    {
      code = 0xFFFDu;
    }

    for(size_t trail = 1u; trail < length && index + trail < utf8.size(); ++trail)
    {
      code = (code << 6) | (static_cast<unsigned char>(utf8[index + trail]) & 0x3Fu);
    }

    result.push_back(code);
    index += length;
  }

  return result;
}

std::wstring EncodeUtf16(const std::u32string& text, size_t begin, size_t end)
{
  std::wstring result;
  result.reserve(end - begin);

  for(size_t index = begin; index < end; ++index)
  {
    const char32_t code = text[index];
    if(code >= 0x10000u)
    {
      const char32_t value = code - 0x10000u;
      result.push_back(static_cast<wchar_t>(0xD800u + (value >> 10)));
      result.push_back(static_cast<wchar_t>(0xDC00u + (value & 0x3FFu)));
    }
    else
    {
      result.push_back(static_cast<wchar_t>(code));
    }
  }

  return result;
}

bool IsSpace(char32_t code)
{
  return code == U' ' || code == U'\t' || code == U'\n' || code == U'\r' || code == 0x00A0u || code == 0x3000u;
}

/**
 * @brief Checks whether @p position starts a text unit.
 *
 * The start and the end of the text are boundaries of every unit. A word takes its
 * trailing white space, as UI Automation expects; a line and a paragraph both end after a
 * line feed, since the Text interface does not expose the layout.
 */
bool IsBoundary(const std::u32string& text, int32_t position, TextUnit unit)
{
  const int32_t length = static_cast<int32_t>(text.size());
  if(position <= 0 || position >= length)
  {
    return true;
  }

  switch(unit)
  {
    case TextUnit_Character:
    {
      return true;
    }
    case TextUnit_Word:
    {
      return !IsSpace(text[position]) && IsSpace(text[position - 1]);
    }
    case TextUnit_Line:
    case TextUnit_Paragraph:
    {
      return text[position - 1] == U'\n';
    }
    default:
    {
      return false;
    }
  }
}

int32_t NextBoundary(const std::u32string& text, int32_t position, TextUnit unit)
{
  const int32_t length = static_cast<int32_t>(text.size());
  do
  {
    ++position;
  } while(position < length && !IsBoundary(text, position, unit));
  return std::min(position, length);
}

int32_t PreviousBoundary(const std::u32string& text, int32_t position, TextUnit unit)
{
  do
  {
    --position;
  } while(position > 0 && !IsBoundary(text, position, unit));
  return std::max(position, 0);
}

/**
 * @brief Gets the start of the unit enclosing @p position.
 */
int32_t UnitStart(const std::u32string& text, int32_t position, TextUnit unit)
{
  return IsBoundary(text, position, unit) ? position : PreviousBoundary(text, position, unit);
}

/**
 * @brief Moves @p position by @p count unit boundaries, stopping at the ends of the text.
 *
 * @return The number of boundaries actually crossed, signed like @p count
 */
int MoveByUnits(const std::u32string& text, int32_t& position, TextUnit unit, int count)
{
  const int32_t length = static_cast<int32_t>(text.size());
  int           moved  = 0;

  while(count > 0 && position < length)
  {
    position = NextBoundary(text, position, unit);
    --count;
    ++moved;
  }
  while(count < 0 && position > 0)
  {
    position = PreviousBoundary(text, position, unit);
    ++count;
    --moved;
  }

  return moved;
}

/**
 * @brief The text of an accessible, read on the event thread.
 */
struct TextSnapshot
{
  Dali::SharedPtr<Accessible> accessible;
  Dali::SharedPtr<Text>       text;
  std::u32string              content;

  int32_t Length() const
  {
    return static_cast<int32_t>(content.size());
  }

  int32_t Clamp(int32_t offset) const
  {
    return std::clamp(offset, 0, Length());
  }
};

/**
 * @brief Reads the text of the accessible with the given id.
 *
 * @return True when the accessible exists and implements the Text interface
 */
bool ReadText(uint32_t id, TextSnapshot& snapshot)
{
  snapshot.accessible = GetAccessibleById(id);
  if(!snapshot.accessible)
  {
    return false;
  }

  snapshot.text = snapshot.accessible->GetFeature<Text>();
  if(!snapshot.text)
  {
    return false;
  }

  // A password is reported as its length only.
  const std::size_t count = snapshot.text->GetCharacterCount();
  if(snapshot.accessible->GetRole() == Dali::Integration::Accessibility::Role::PASSWORD_TEXT)
  {
    snapshot.content.assign(count, U'●');
  }
  else
  {
    snapshot.content = DecodeUtf8(snapshot.text->GetText(0u, count));
  }
  return true;
}

/**
 * @brief Converts window coordinates of @p window to screen coordinates.
 */
void ToScreen(HWND window, Dali::Bounds& extents)
{
  POINT origin{0, 0};
  if(ClientToScreen(window, &origin))
  {
    extents.x += static_cast<float>(origin.x);
    extents.y += static_cast<float>(origin.y);
  }
}

} // unnamed namespace

// TextProvider

TextProvider::TextProvider(uint32_t id, HWND window)
: mId(id),
  mWindow(window)
{
}

TextProvider* TextProvider::New(uint32_t id, HWND window)
{
  return new TextProvider(id, window);
}

HRESULT STDMETHODCALLTYPE TextProvider::QueryInterface(REFIID iid, void** object)
{
  if(!object)
  {
    return E_POINTER;
  }

  *object = nullptr;
  if(iid == IID_IUnknown || iid == IID_ITextProvider)
  {
    *object = static_cast<ITextProvider*>(this);
    AddRef();
    return S_OK;
  }
  return E_NOINTERFACE;
}

ULONG STDMETHODCALLTYPE TextProvider::AddRef()
{
  return InternalAddRef();
}

ULONG STDMETHODCALLTYPE TextProvider::Release()
{
  return InternalRelease();
}

HRESULT STDMETHODCALLTYPE TextProvider::GetSelection(SAFEARRAY** selection)
{
  if(!selection)
  {
    return E_POINTER;
  }

  *selection = nullptr;
  return RunOnEventThread(mWindow, [this, selection]() -> HRESULT
  {
    TextSnapshot snapshot;
    if(!ReadText(mId, snapshot))
    {
      return ELEMENT_NOT_AVAILABLE;
    }

    auto    range = snapshot.text->GetRangeOfSelection(0u);
    int32_t start = snapshot.Clamp(range.startOffset);
    int32_t end   = snapshot.Clamp(range.endOffset);
    if(start == end)
    {
      // No selection: report the caret as a degenerate range.
      start = end = snapshot.Clamp(static_cast<int32_t>(snapshot.text->GetCursorOffset()));
    }
    if(start > end)
    {
      std::swap(start, end);
    }

    std::vector<IUnknown*> ranges{static_cast<ITextRangeProvider*>(TextRangeProvider::New(mId, mWindow, start, end))};
    return MakeUnknownArray(ranges, selection);
  });
}

HRESULT STDMETHODCALLTYPE TextProvider::GetVisibleRanges(SAFEARRAY** ranges)
{
  if(!ranges)
  {
    return E_POINTER;
  }

  *ranges = nullptr;
  return RunOnEventThread(mWindow, [this, ranges]() -> HRESULT
  {
    TextSnapshot snapshot;
    if(!ReadText(mId, snapshot))
    {
      return ELEMENT_NOT_AVAILABLE;
    }

    std::vector<IUnknown*> visible{static_cast<ITextRangeProvider*>(TextRangeProvider::New(mId, mWindow, 0, snapshot.Length()))};
    return MakeUnknownArray(visible, ranges);
  });
}

HRESULT STDMETHODCALLTYPE TextProvider::RangeFromChild(IRawElementProviderSimple* child, ITextRangeProvider** range)
{
  if(!range)
  {
    return E_POINTER;
  }

  // DALi text does not embed child elements.
  *range = nullptr;
  return E_INVALIDARG;
}

HRESULT STDMETHODCALLTYPE TextProvider::RangeFromPoint(UiaPoint point, ITextRangeProvider** range)
{
  if(!range)
  {
    return E_POINTER;
  }

  *range = nullptr;
  return RunOnEventThread(mWindow, [this, point, range]() -> HRESULT
  {
    TextSnapshot snapshot;
    if(!ReadText(mId, snapshot))
    {
      return ELEMENT_NOT_AVAILABLE;
    }

    // Pick the character whose centre is closest to the point.
    int32_t    nearest  = 0;
    double     distance = -1.0;
    const auto count    = std::min(snapshot.Length(), MAX_HIT_TEST_CHARACTERS);
    for(int32_t index = 0; index < count; ++index)
    {
      Dali::Bounds extents = snapshot.text->GetRangeExtents(static_cast<std::size_t>(index), static_cast<std::size_t>(index + 1), CoordinateType::WINDOW);
      ToScreen(mWindow, extents);

      const double dx      = point.x - (extents.x + extents.width / 2.0);
      const double dy      = point.y - (extents.y + extents.height / 2.0);
      const double current = dx * dx + dy * dy;
      if(distance < 0.0 || current < distance)
      {
        distance = current;
        nearest  = index;
      }
    }

    *range = TextRangeProvider::New(mId, mWindow, nearest, nearest);
    return S_OK;
  });
}

HRESULT STDMETHODCALLTYPE TextProvider::get_DocumentRange(ITextRangeProvider** range)
{
  if(!range)
  {
    return E_POINTER;
  }

  *range = nullptr;
  return RunOnEventThread(mWindow, [this, range]() -> HRESULT
  {
    TextSnapshot snapshot;
    if(!ReadText(mId, snapshot))
    {
      return ELEMENT_NOT_AVAILABLE;
    }

    *range = TextRangeProvider::New(mId, mWindow, 0, snapshot.Length());
    return S_OK;
  });
}

HRESULT STDMETHODCALLTYPE TextProvider::get_SupportedTextSelection(SupportedTextSelection* selection)
{
  if(!selection)
  {
    return E_POINTER;
  }

  *selection = SupportedTextSelection_Single;
  return S_OK;
}

// TextRangeProvider

TextRangeProvider::TextRangeProvider(uint32_t id, HWND window, int32_t start, int32_t end)
: mId(id),
  mWindow(window),
  mStart(start),
  mEnd(end)
{
}

TextRangeProvider* TextRangeProvider::New(uint32_t id, HWND window, int32_t start, int32_t end)
{
  return new TextRangeProvider(id, window, std::min(start, end), std::max(start, end));
}

TextRangeProvider* TextRangeProvider::FromInterface(ITextRangeProvider* range) const
{
  if(!range)
  {
    return nullptr;
  }

  void* object = nullptr;
  if(FAILED(range->QueryInterface(IID_DaliTextRange, &object)) || !object)
  {
    return nullptr;
  }

  // The caller still holds its own reference to the range.
  auto* result = static_cast<TextRangeProvider*>(object);
  result->Release();

  return result->mId == mId ? result : nullptr;
}

HRESULT STDMETHODCALLTYPE TextRangeProvider::QueryInterface(REFIID iid, void** object)
{
  if(!object)
  {
    return E_POINTER;
  }

  *object = nullptr;
  if(iid == IID_IUnknown || iid == IID_ITextRangeProvider)
  {
    *object = static_cast<ITextRangeProvider*>(this);
  }
  else if(iid == IID_DaliTextRange)
  {
    *object = this;
  }
  else
  {
    return E_NOINTERFACE;
  }

  AddRef();
  return S_OK;
}

ULONG STDMETHODCALLTYPE TextRangeProvider::AddRef()
{
  return InternalAddRef();
}

ULONG STDMETHODCALLTYPE TextRangeProvider::Release()
{
  return InternalRelease();
}

// The endpoints are only ever read and changed on the event thread, which serialises the
// calls that different clients make on the same range.

HRESULT STDMETHODCALLTYPE TextRangeProvider::Clone(ITextRangeProvider** clone)
{
  if(!clone)
  {
    return E_POINTER;
  }

  *clone = nullptr;
  return RunOnEventThread(mWindow, [this, clone]() -> HRESULT
  {
    *clone = TextRangeProvider::New(mId, mWindow, mStart, mEnd);
    return S_OK;
  });
}

HRESULT STDMETHODCALLTYPE TextRangeProvider::Compare(ITextRangeProvider* range, BOOL* same)
{
  if(!same)
  {
    return E_POINTER;
  }

  *same              = FALSE;
  TextRangeProvider* other = FromInterface(range);
  if(!other)
  {
    return E_INVALIDARG;
  }

  return RunOnEventThread(mWindow, [this, other, same]() -> HRESULT
  {
    *same = (mStart == other->mStart && mEnd == other->mEnd) ? TRUE : FALSE;
    return S_OK;
  });
}

HRESULT STDMETHODCALLTYPE TextRangeProvider::CompareEndpoints(TextPatternRangeEndpoint endpoint, ITextRangeProvider* targetRange, TextPatternRangeEndpoint targetEndpoint, int* compareValue)
{
  if(!compareValue)
  {
    return E_POINTER;
  }

  *compareValue            = 0;
  TextRangeProvider* other = FromInterface(targetRange);
  if(!other)
  {
    return E_INVALIDARG;
  }

  return RunOnEventThread(mWindow, [this, other, endpoint, targetEndpoint, compareValue]() -> HRESULT
  {
    const int32_t mine   = endpoint == TextPatternRangeEndpoint_Start ? mStart : mEnd;
    const int32_t theirs = targetEndpoint == TextPatternRangeEndpoint_Start ? other->mStart : other->mEnd;
    *compareValue        = mine < theirs ? -1 : (mine > theirs ? 1 : 0);
    return S_OK;
  });
}

HRESULT STDMETHODCALLTYPE TextRangeProvider::ExpandToEnclosingUnit(TextUnit unit)
{
  return RunOnEventThread(mWindow, [this, unit]() -> HRESULT
  {
    TextSnapshot snapshot;
    if(!ReadText(mId, snapshot))
    {
      return ELEMENT_NOT_AVAILABLE;
    }

    const int32_t start = snapshot.Clamp(mStart);
    mStart              = UnitStart(snapshot.content, start, unit);
    mEnd                = mStart < snapshot.Length() ? NextBoundary(snapshot.content, mStart, unit) : mStart;
    return S_OK;
  });
}

HRESULT STDMETHODCALLTYPE TextRangeProvider::FindAttribute(TEXTATTRIBUTEID attributeId, VARIANT value, BOOL backward, ITextRangeProvider** found)
{
  if(!found)
  {
    return E_POINTER;
  }

  // Text attributes are not exposed, so no range carries the one asked for.
  *found = nullptr;
  return S_OK;
}

HRESULT STDMETHODCALLTYPE TextRangeProvider::FindText(BSTR text, BOOL backward, BOOL ignoreCase, ITextRangeProvider** found)
{
  if(!found)
  {
    return E_POINTER;
  }

  *found = nullptr;
  if(!text || SysStringLen(text) == 0u)
  {
    return E_INVALIDARG;
  }

  const std::u32string needle = DecodeUtf8(ToUtf8(text, static_cast<int>(SysStringLen(text))));

  return RunOnEventThread(mWindow, [this, &needle, backward, ignoreCase, found]() -> HRESULT
  {
    TextSnapshot snapshot;
    if(!ReadText(mId, snapshot))
    {
      return ELEMENT_NOT_AVAILABLE;
    }

    const int32_t  start    = snapshot.Clamp(mStart);
    const int32_t  end      = snapshot.Clamp(mEnd);
    std::u32string haystack = snapshot.content.substr(static_cast<size_t>(start), static_cast<size_t>(end - start));
    std::u32string pattern  = needle;

    if(ignoreCase)
    {
      auto lower = [](char32_t code)
      { return code < 0x10000u ? static_cast<char32_t>(std::towlower(static_cast<wint_t>(code))) : code; };
      std::transform(haystack.begin(), haystack.end(), haystack.begin(), lower);
      std::transform(pattern.begin(), pattern.end(), pattern.begin(), lower);
    }

    const size_t position = backward ? haystack.rfind(pattern) : haystack.find(pattern);
    if(position != std::u32string::npos)
    {
      const int32_t foundStart = start + static_cast<int32_t>(position);
      *found                   = TextRangeProvider::New(mId, mWindow, foundStart, foundStart + static_cast<int32_t>(pattern.size()));
    }
    return S_OK;
  });
}

HRESULT STDMETHODCALLTYPE TextRangeProvider::GetAttributeValue(TEXTATTRIBUTEID attributeId, VARIANT* value)
{
  if(!value)
  {
    return E_POINTER;
  }

  VariantInit(value);
  return RunOnEventThread(mWindow, [this, attributeId, value]() -> HRESULT
  {
    auto accessible = GetAccessibleById(mId);
    if(!accessible)
    {
      return ELEMENT_NOT_AVAILABLE;
    }

    if(attributeId == UIA_IsReadOnlyAttributeId)
    {
      MakeVariantBool(!accessible->GetStates()[State::EDITABLE], value);
      return S_OK;
    }

    // Every other attribute is reported as not supported.
    IUnknown* notSupported = nullptr;
    if(SUCCEEDED(UiaGetReservedNotSupportedValue(&notSupported)) && notSupported)
    {
      // The reserved value is a singleton that is not reference counted by the caller.
      notSupported->AddRef();
      MakeVariantUnknown(notSupported, value);
    }
    return S_OK;
  });
}

HRESULT STDMETHODCALLTYPE TextRangeProvider::GetBoundingRectangles(SAFEARRAY** rectangles)
{
  if(!rectangles)
  {
    return E_POINTER;
  }

  *rectangles = nullptr;
  return RunOnEventThread(mWindow, [this, rectangles]() -> HRESULT
  {
    TextSnapshot snapshot;
    if(!ReadText(mId, snapshot))
    {
      return ELEMENT_NOT_AVAILABLE;
    }

    std::vector<double> values;

    const int32_t start = snapshot.Clamp(mStart);
    const int32_t end   = snapshot.Clamp(mEnd);
    if(snapshot.accessible->GetStates()[State::SHOWING] && snapshot.Length() > 0)
    {
      // A degenerate range is the caret: report the leading edge of the next character.
      const bool    caret     = start == end;
      const int32_t rectStart = caret ? std::min(start, snapshot.Length() - 1) : start;
      const int32_t rectEnd   = caret ? rectStart + 1 : end;

      Dali::Bounds extents = snapshot.text->GetRangeExtents(static_cast<std::size_t>(rectStart), static_cast<std::size_t>(rectEnd), CoordinateType::WINDOW);
      ToScreen(mWindow, extents);

      if(caret)
      {
        if(start >= snapshot.Length())
        {
          extents.x += extents.width;
        }
        extents.width = 1.0f;
      }

      if(extents.height > 0.0f)
      {
        values = {extents.x, extents.y, extents.width, extents.height};
      }
    }

    return MakeDoubleArray(values, rectangles);
  });
}

HRESULT STDMETHODCALLTYPE TextRangeProvider::GetEnclosingElement(IRawElementProviderSimple** element)
{
  if(!element)
  {
    return E_POINTER;
  }

  *element = nullptr;
  return RunOnEventThread(mWindow, [this, element]() -> HRESULT
  {
    auto accessible = GetAccessibleById(mId);
    if(!accessible)
    {
      return ELEMENT_NOT_AVAILABLE;
    }

    *element = static_cast<IRawElementProviderSimple*>(ElementProvider::Get(accessible.Get(), mWindow));
    return *element ? S_OK : ELEMENT_NOT_AVAILABLE;
  });
}

HRESULT STDMETHODCALLTYPE TextRangeProvider::GetText(int maxLength, BSTR* text)
{
  if(!text)
  {
    return E_POINTER;
  }

  *text = nullptr;
  if(maxLength < -1)
  {
    return E_INVALIDARG;
  }

  return RunOnEventThread(mWindow, [this, maxLength, text]() -> HRESULT
  {
    TextSnapshot snapshot;
    if(!ReadText(mId, snapshot))
    {
      return ELEMENT_NOT_AVAILABLE;
    }

    const int32_t start = snapshot.Clamp(mStart);
    const int32_t end   = snapshot.Clamp(mEnd);

    std::wstring wide = EncodeUtf16(snapshot.content, static_cast<size_t>(start), static_cast<size_t>(end));
    if(maxLength >= 0 && wide.size() > static_cast<size_t>(maxLength))
    {
      wide.resize(static_cast<size_t>(maxLength));
    }

    *text = SysAllocStringLen(wide.data(), static_cast<UINT>(wide.size()));
    return *text ? S_OK : E_OUTOFMEMORY;
  });
}

HRESULT STDMETHODCALLTYPE TextRangeProvider::Move(TextUnit unit, int count, int* moved)
{
  if(!moved)
  {
    return E_POINTER;
  }

  *moved = 0;
  return RunOnEventThread(mWindow, [this, unit, count, moved]() -> HRESULT
  {
    TextSnapshot snapshot;
    if(!ReadText(mId, snapshot))
    {
      return ELEMENT_NOT_AVAILABLE;
    }

    const bool degenerate = mStart == mEnd;
    int32_t    position   = UnitStart(snapshot.content, snapshot.Clamp(mStart), unit);

    *moved = MoveByUnits(snapshot.content, position, unit, count);

    // A range that covered a unit keeps covering one; a caret stays a caret.
    if(degenerate)
    {
      mStart = mEnd = position;
    }
    else if(position >= snapshot.Length() && *moved > 0)
    {
      // Moved past the last unit: there is no further unit to cover.
      mStart = PreviousBoundary(snapshot.content, snapshot.Length(), unit);
      mEnd   = snapshot.Length();
      --*moved;
    }
    else
    {
      mStart = position;
      mEnd   = NextBoundary(snapshot.content, position, unit);
    }
    return S_OK;
  });
}

HRESULT STDMETHODCALLTYPE TextRangeProvider::MoveEndpointByUnit(TextPatternRangeEndpoint endpoint, TextUnit unit, int count, int* moved)
{
  if(!moved)
  {
    return E_POINTER;
  }

  *moved = 0;
  return RunOnEventThread(mWindow, [this, endpoint, unit, count, moved]() -> HRESULT
  {
    TextSnapshot snapshot;
    if(!ReadText(mId, snapshot))
    {
      return ELEMENT_NOT_AVAILABLE;
    }

    const bool isStart  = endpoint == TextPatternRangeEndpoint_Start;
    int32_t    position = snapshot.Clamp(isStart ? mStart : mEnd);

    *moved = MoveByUnits(snapshot.content, position, unit, count);

    // Moving one endpoint past the other drags the other one along.
    if(isStart)
    {
      mStart = position;
      mEnd   = std::max(snapshot.Clamp(mEnd), position);
    }
    else
    {
      mEnd   = position;
      mStart = std::min(snapshot.Clamp(mStart), position);
    }
    return S_OK;
  });
}

HRESULT STDMETHODCALLTYPE TextRangeProvider::MoveEndpointByRange(TextPatternRangeEndpoint endpoint, ITextRangeProvider* targetRange, TextPatternRangeEndpoint targetEndpoint)
{
  TextRangeProvider* other = FromInterface(targetRange);
  if(!other)
  {
    return E_INVALIDARG;
  }

  return RunOnEventThread(mWindow, [this, other, endpoint, targetEndpoint]() -> HRESULT
  {
    const int32_t position = targetEndpoint == TextPatternRangeEndpoint_Start ? other->mStart : other->mEnd;
    if(endpoint == TextPatternRangeEndpoint_Start)
    {
      mStart = position;
      mEnd   = std::max(mEnd, position);
    }
    else
    {
      mEnd   = position;
      mStart = std::min(mStart, position);
    }
    return S_OK;
  });
}

HRESULT STDMETHODCALLTYPE TextRangeProvider::Select()
{
  return RunOnEventThread(mWindow, [this]() -> HRESULT
  {
    TextSnapshot snapshot;
    if(!ReadText(mId, snapshot))
    {
      return ELEMENT_NOT_AVAILABLE;
    }

    const auto start = static_cast<std::size_t>(snapshot.Clamp(mStart));
    const auto end   = static_cast<std::size_t>(snapshot.Clamp(mEnd));

    if(start == end)
    {
      snapshot.text->RemoveSelection(0u);
      return snapshot.text->SetCursorOffset(start) ? S_OK : INVALID_OPERATION;
    }

    return snapshot.text->SetRangeOfSelection(0u, start, end) ? S_OK : INVALID_OPERATION;
  });
}

HRESULT STDMETHODCALLTYPE TextRangeProvider::AddToSelection()
{
  // Only a single selection is supported. @see TextProvider::get_SupportedTextSelection()
  return INVALID_OPERATION;
}

HRESULT STDMETHODCALLTYPE TextRangeProvider::RemoveFromSelection()
{
  return INVALID_OPERATION;
}

HRESULT STDMETHODCALLTYPE TextRangeProvider::ScrollIntoView(BOOL alignToTop)
{
  // The Text interface offers no way to scroll a text control.
  return S_OK;
}

HRESULT STDMETHODCALLTYPE TextRangeProvider::GetChildren(SAFEARRAY** children)
{
  if(!children)
  {
    return E_POINTER;
  }

  return MakeUnknownArray({}, children);
}

} //namespace DALI_NAMESPACE::Accessibility::Uia
