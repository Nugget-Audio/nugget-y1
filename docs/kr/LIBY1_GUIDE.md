# `liby1` → InniLib 마이그레이션 안내

> **`liby1`은 [InniLib 2.0](INNILIB_GUIDE.md)으로 통합·업그레이드되었습니다.**

InniLib은 **Innioasis Y1**, **Innioasis Y2** 및 **향후 모델**을 하나의 순수 C HAL(`innilib/include/innilib.h`, `inni_*` API, `libinni.a` / `libinni.so`)로 지원합니다.

- 기존 `#include "liby1.h"` 또는 `liby1.a` / `liby1.so`를 사용하는 프로젝트는 호환 심(`innilib/include/liby1.h` 및 `liby1/Makefile`)을 통해 수정 없이 계속 빌드됩니다.
- 신규 개발 및 전체 API 문서는 **[InniLib 개발자 가이드](INNILIB_GUIDE.md)**를 참고하세요.
