#!/bin/bash
# Build sshd for this machine, with the sanitizers on: build.sh OUTDIR
O=${1:?outdir}; R=$(cd "$(dirname "$0")/../.." && pwd)
M=${MBEDTLS_DIR:-$HOME/.pico-sdk/sdk/2.3.1/lib/mbedtls}       # 3.6, as the board has
[ -f "$M/library/aesce.c" ] || { echo "no mbedTLS 3.6 in $M; set MBEDTLS_DIR"; exit 1; }
mkdir -p "$O/common" "$O/modules/sshd" "$O/third_party" "$O/obj" || exit 1
# sshd includes ../../common/ubiqos_abi.h, so it is compiled from a tree where
# that is the one here.
# This one thing is the board's own, taken from its header.
{ cat "$R/tools/sshd_host/ubiqos_abi.h" | sed '$d'
  sed -n '/^static inline void ubiqos_pretty_name/,/^}/p' "$R/common/ubiqos_abi.h"; echo '#endif'; } > "$O/common/ubiqos_abi.h"
cp "$R"/modules/sshd/*.[ch] "$O/modules/sshd/" || exit 1
ln -sfn "$R/third_party/mlkem768" "$O/third_party/mlkem768"
F="-g -O1 -fsanitize=address,undefined -fno-sanitize-recover=undefined"
F="$F -I$M/include -I$R/lib/tls -I$O/common -DMBEDTLS_CONFIG_FILE=\"ubiqos_mbedtls_config.h\""
L="aes aesce aesni asn1parse asn1write bignum bignum_core bignum_mod bignum_mod_raw block_cipher
   cipher cipher_wrap constant_time ctr_drbg ecdsa ecp ecp_curves ecp_curves_new entropy entropy_poll
   gcm md oid platform platform_util sha1 sha256 sha512 chacha20 poly1305 chachapoly"
for f in $L; do
    [ "$O/obj/$f.o" -nt "$R/lib/tls/ubiqos_mbedtls_config.h" ] || clang $F -w -c "$M/library/$f.c" -o "$O/obj/$f.o" || exit 1
done
for f in "$R"/third_party/mlkem768/*.c; do
    clang $F -w -c "$f" -o "$O/obj/kem_$(basename "$f" .c).o" || exit 1
done
for f in sshd sftp; do
    clang $F -Wall -Wextra -Wno-unused-parameter -std=gnu23 -c "$O/modules/sshd/$f.c" -o "$O/obj/$f.o" || exit 1
done
clang $F -Wall -Wextra -c "$R/tools/sshd_host/host.c" -o "$O/obj/host.o" || exit 1
clang -fsanitize=address,undefined "$O"/obj/*.o -o "$O/sshd" && echo "$O/sshd"
