// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2027 Tunix contributors

#pragma once

namespace network::resolver {
// IANA root-anchors.xml, validated against root-anchors.p7s and the published
// ICANN bundle (RFC 9718). The overlapping DS records permit KSK rollover.
// Update these with the signed network-srv, independently of HTTPS trust.
inline constexpr const char* built_in_anchors[] = {
    ". IN DS 20326 8 2 E06D44B80B8F1D39A95C0B0D7C65D08458E880409BBC683457104237C7F8EC8D",
    ". IN DS 38696 8 2 683D2D0ACB8C9B712A1948B27F741219298D0A450D612C483AF444A4C0FB2B16",
};
}
