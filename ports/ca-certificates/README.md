# Mozilla CA trust bundle

| Package input | Pinned value or source |
| --- | --- |
| Certificate bundle | [curl's extraction of Mozilla certdata](https://curl.se/ca/cacert.pem). Its header records the extraction date and Mozilla source URL. |
| SHA-256 | `427c064216761a1e72a8b30f0d954d08cb6e4435a82091fb865afd20c8497285` |
| License | MPL-2.0, distributed in `files/LICENSE`. |

Builds use the pinned bundle. To update it, review the trust changes and
compare its digest with the [published checksum](https://curl.se/ca/cacert.pem.sha256),
as verified for the current copy.
