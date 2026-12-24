# Developer Certificate of Origin (DCO)

日本語: Chrox への貢献（パッチ・プルリクエスト）は、下の Developer Certificate of Origin 1.1 に同意したことを、各コミットの最後に
`Signed-off-by: 名前 <メールアドレス>` の 1 行で示してください（`git commit -s` で自動的に付きます）。CLA（著作権の譲渡）は求めません。
Chrox のソースは Apache License 2.0（`LICENSE-APACHE`）で公開されます。Fascon コンパイラ本体は従来どおり MIT / Apache-2.0 のデュアルライセンスです。

English: every commit contributed to Chrox must end with a `Signed-off-by: Name <email>` line (`git commit -s` adds it),
which states that you agree to the Developer Certificate of Origin 1.1 below. No CLA (no copyright assignment) is asked
for. Chrox is published under the Apache License 2.0 (`LICENSE-APACHE`); the Fascon compiler itself stays dual-licensed
MIT / Apache-2.0.

```
Developer Certificate of Origin
Version 1.1

Copyright (C) 2004, 2006 The Linux Foundation and its contributors.

Everyone is permitted to copy and distribute verbatim copies of this
license document, but changing it is not allowed.


Developer's Certificate of Origin 1.1

By making a contribution to this project, I certify that:

(a) The contribution was created in whole or in part by me and I
    have the right to submit it under the open source license
    indicated in the file; or

(b) The contribution is based upon previous work that, to the best
    of my knowledge, is covered under an appropriate open source
    license and I have the right under that license to submit that
    work with modifications, whether created in whole or in part
    by me, under the same open source license (unless I am
    permitted to submit under a different license), as indicated
    in the file; or

(c) The contribution was provided directly to me by some other
    person who certified (a), (b) or (c) and I have not modified
    it.

(d) I understand and agree that this project and the contribution
    are public and that a record of the contribution (including all
    personal information I submit with it, including my sign-off) is
    maintained indefinitely and may be redistributed consistent with
    this project or the open source license(s) involved.
```

## ライセンスの決まり / License rules for contributions

- `extern "C"` で静的リンクしてよいのは MIT / BSD / ISC / Apache-2.0 のライブラリだけです。GPL / LGPL のコードの静的リンクは受け付けません。
  Only MIT / BSD / ISC / Apache-2.0 libraries may be linked statically through `extern "C"`; GPL / LGPL code is never linked.
- 再配布に制限のあるファームウェアは oss-public の ISO に入れません（`tools/chrox/chrox-fetch-firmware.py` を参照）。
  Firmware with redistribution limits never goes into the oss-public ISO (see `tools/chrox/chrox-fetch-firmware.py`).
- 新しい第三者の部品は `THIRD_PARTY_NOTICES.md` と `tools/chrox/assets.json`（ハッシュ固定）に必ず記録してください。
  Every new third-party component is recorded in `THIRD_PARTY_NOTICES.md` and pinned by hash in `tools/chrox/assets.json`.
