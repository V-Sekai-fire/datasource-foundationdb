// Fixture for the key inventory self-test: tag constants and a declaration that must not count.
inline constexpr uint8_t PLANTED_TAG = 97;
inline constexpr uint8_t NODE_TAG = 54;
inline std::string authKey(uint8_t p_tag, uint32_t p_zone, uint32_t p_gid);
