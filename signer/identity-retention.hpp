// SPDX-License-Identifier: AGPL-3.0-or-later
// Preserve the application identity during local re-signing, as in nx789j
// Wave41 (3f19b62) and Wave42 (3f59b4a). Included inside ldid's namespace.
// Keep the existing ad-hoc trust classification and entitlement contents.

static uint32_t IdentityBE32(const uint8_t *p) {
    return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 |
        uint32_t(p[2]) << 8 | uint32_t(p[3]);
}

static bool IdentityStringValid(const std::string &value, bool team) {
    if (value.empty() || value.size() >= (team ? 64u : 256u)) return false;
    for (unsigned char c : value) {
        if (team) {
            if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                    (c >= '0' && c <= '9'))) return false;
        } else if (c < 0x20 || c > 0x7e || c == '/' || c == '\\') return false;
    }
    return true;
}

static std::string ExistingCodeDirectoryString(const MachHeader &header,
        size_t field, uint32_t minimum_version) {
    const auto *base = static_cast<const uint8_t *>(header.GetBase());
    const size_t file_size = header.GetSize();
    for (const auto *command : header.GetLoadCommands()) {
        if (header.Swap(command->cmd) != LC_CODE_SIGNATURE ||
                header.Swap(command->cmdsize) < sizeof(linkedit_data_command)) continue;
        const auto *signature = reinterpret_cast<const linkedit_data_command *>(command);
        const size_t offset = header.Swap(signature->dataoff);
        const size_t size = header.Swap(signature->datasize);
        if (offset > file_size || size > file_size - offset || size < 12) continue;
        const uint8_t *blob = base + offset;
        const size_t length = IdentityBE32(blob + 4);
        const size_t count = IdentityBE32(blob + 8);
        if (IdentityBE32(blob) != 0xfade0cc0 || length < 12 || length > size ||
                count > (length - 12) / 8) continue;
        for (unsigned pass = 0; pass != 2; ++pass) {
            for (size_t i = 0; i < count; ++i) {
                const uint32_t slot = IdentityBE32(blob + 12 + i * 8);
                if (pass == 0 ? slot != 0 : (slot < 0x1000 || slot > 0x1005)) continue;
                const size_t at = IdentityBE32(blob + 16 + i * 8);
                if (at < 12 + count * 8 || at > length || length - at < 12) continue;
                const uint8_t *cd = blob + at;
                const size_t cd_length = IdentityBE32(cd + 4);
                if (IdentityBE32(cd) != 0xfade0c02 || cd_length > length - at ||
                        cd_length < field + 4 || IdentityBE32(cd + 8) < minimum_version) continue;
                const size_t string_at = IdentityBE32(cd + field);
                if (string_at < field + 4 || string_at >= cd_length) continue;
                const auto *text = reinterpret_cast<const char *>(cd + string_at);
                const auto *end = static_cast<const char *>(memchr(text, 0, cd_length - string_at));
                if (!end) continue;
                std::string value(text, end);
                if (IdentityStringValid(value, field == 48)) return value;
            }
        }
    }
    return {};
}

static std::string IdentityEntitlement(const std::string &entitlements, const char *key) {
    if (entitlements.empty()) return {};
    auto dictionary(plist(entitlements));
    _scope({ plist_free(dictionary); });
    if (plist_get_node_type(dictionary) != PLIST_DICT) return {};
    auto item(plist_dict_get_item(dictionary, key));
    if (!item || plist_get_node_type(item) != PLIST_STRING) return {};
    uint64_t length = 0;
    const char *value = plist_get_string_ptr(item, &length);
    if (!value || length == 0 || length >= 256) return {};
    return std::string(value, size_t(length));
}

static std::string PreservedSigningTeam(const MachHeader &header,
        const std::string &entitlements, const std::string &explicit_team) {
    if (!explicit_team.empty()) return explicit_team;
    auto team(ExistingCodeDirectoryString(header, 48, 0x20200));
    if (!team.empty()) return team;
    team = IdentityEntitlement(entitlements, "com.apple.developer.team-identifier");
    if (IdentityStringValid(team, true)) return team;
    const auto app(IdentityEntitlement(entitlements, "application-identifier"));
    const auto dot(app.find('.'));
    if (dot == 10 && dot + 1 < app.size()) {
        team = app.substr(0, dot);
        if (IdentityStringValid(team, true)) return team;
    }
    return {};
}

static std::string PreservedSigningIdentifier(const MachHeader &header) {
    auto identifier(ExistingCodeDirectoryString(header, 20, 0));
    // Repair the observed older fpdec temporary-file identifier from the
    // preserved application entitlement; new installs retain their original CD.
    if (identifier.find(".fpdec.") != std::string::npos &&
            identifier.size() >= 4 && identifier.compare(identifier.size() - 4, 4, ".tmp") == 0) {
        std::string entitlements;
        Analyze(header, fun([&](const char *data, size_t size) { entitlements.assign(data, size); }));
        const auto app(IdentityEntitlement(entitlements, "application-identifier"));
        const auto dot(app.find('.'));
        if (dot == 10 && dot + 1 < app.size() && IdentityStringValid(app.substr(0, dot), true)) {
            const auto bundle(app.substr(dot + 1));
            if (IdentityStringValid(bundle, false)) return bundle;
        }
    }
    return identifier;
}
