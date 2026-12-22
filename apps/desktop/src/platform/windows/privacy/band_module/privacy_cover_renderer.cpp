/*
 * @Author: DI JUNKUN
 * @Date: 2026-09-11
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#include "privacy_cover_renderer.h"

#include "../privacy_cover_renderer_inline.h"

namespace crossdesk {

bool DrawPrivacyCover(HDC dc, const RECT& rect, UINT dpi, HINSTANCE module,
                      const wchar_t* unlock_hint, PrivacyCoverStyle style) {
  return DrawPrivacyCoverInline(dc, rect, dpi, module, unlock_hint, style);
}

}  // namespace crossdesk
