# Android shell

Single-game APK: own label "Devil May Cry 5", own icon/launcher,
touch controls + gamepad, private saves, diagnostic log export.

Packaging lands at milestone M3/M4 (first frame). CI already builds
the host runtime and, once the shell exists, signs the APK with a
stable keystore from Actions secrets
(`DMC5_RECOMP_SIGN_KEYSTORE_B64` / `DMC5_RECOMP_SIGN_PASS`) so updates
install in place. Never commit a keystore.
