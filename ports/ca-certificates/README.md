# Mozilla CA trust bundle

Pinned curl-maintained Mozilla bundle from https://curl.se/ca/cacert.pem.
SHA-256: `427c064216761a1e72a8b30f0d954d08cb6e4435a82091fb865afd20c8497285`.
The published https://curl.se/ca/cacert.pem.sha256 matched at retrieval.
See the bundle header for its extraction date and Mozilla source URL.
Mozilla certdata is covered by MPL-2.0; `files/LICENSE` preserves that license.
Update explicitly, review trust changes and verify the published checksum;
builds never silently replace the trust store with current network contents.
