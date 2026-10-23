Monocypher 4.0.2 (https://monocypher.org), vendored unchanged: src/monocypher.c, src/monocypher.h,
LICENCE.md and AUTHORS.md of monocypher-4.0.2.tar.gz (sha256 38d07179738c0c90677dba3ceb7a7b8496bcfea758ba1a53e803fed30ae0879c,
the same from monocypher.org/download and the GitHub release 4.0.2; fetched 2026-10-23). Licence: CC0 1.0 or
2-clause BSD, at your choice (LICENCE.md). Git may convert the files to CRLF line endings; nothing else changed.

Used by src/netcrypt.c (which #includes monocypher.c, so build lines add only netcrypt.c): X25519, EdDSA
(BLAKE2b), XChaCha20-Poly1305, BLAKE2b, Argon2i. MSVC warning C4244 at monocypher.c line 881 (an intended
u64 -> u32 truncation) is silenced around that #include only.
