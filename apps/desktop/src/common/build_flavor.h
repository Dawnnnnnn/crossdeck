#ifndef CROSSDESK_COMMON_BUILD_FLAVOR_H_
#define CROSSDESK_COMMON_BUILD_FLAVOR_H_

namespace crossdesk {

#if defined(__OHOS__)
inline constexpr bool IsPortableBuild() noexcept { return false; }
#else
// Defined by the executable target from CROSSDESK_PORTABLE so shared GUI
// objects compile identically for installed and portable distributions.
bool IsPortableBuild() noexcept;
#endif

}  // namespace crossdesk

#endif
