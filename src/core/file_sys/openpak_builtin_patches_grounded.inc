// B46B22D9AC7E567BED7F1330B017C10700000000.ips, 19 bytes,
// sha256 15706abcc21105ad40d46697f6f8577a319a28b493c559432f286d480aba820b
// (Grounded Switch v1.13 / 1.4.7.4815 Rel: patches FPlatformUserBridgeSwitch::QueryUserInfo
// return instruction at header-included offset 0x226588C from `and w0, w19, #0x1` to
// `mov w0, wzr` so FOnlineAsyncTaskPlayFabReadFriendList State 11 advances after synchronous
// FOnlineUserSwitch::QueryUserInfo instead of waiting forever for a discarded delegate).
constexpr std::array<u8, 19> GroundedFriendsIps{
    0x49, 0x50, 0x53, 0x33, 0x32, 0x02, 0x26, 0x58, 0x8C, 0x00, 0x04, 0xE0, 0x03, 0x1F, 0x2A, 0x45,
    0x45, 0x4F, 0x46,
};
