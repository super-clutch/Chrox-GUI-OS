# Chrox 1.0 security notes / セキュリティと輸出管理

**日本語** | [English](#english)

## 暗号について（輸出管理の判断材料）

Chrox 1.0 の配布物（ISO・ソース）に含まれる暗号に関わる機能は、次のとおりです。

| 項目 | Chrox 1.0 の状態 |
| --- | --- |
| 通信の暗号化（TLS 1.3、AES-256、ハイブリッド PQC、WPA3） | **入っていません。** ブラウザは `https://` を断り、その旨を画面に出します。Wi-Fi のドライバもありません |
| 独自の暗号アルゴリズム | **使っていません。** 将来も、国際標準（TLS 1.3 = RFC 8446、AES-256-GCM、X25519 + ML-KEM のハイブリッド鍵交換、WPA3-SAE）を、MIT / BSD / ISC / Apache-2.0 の公開ライブラリ（BearSSL・mbedTLS など）経由でだけ使う方針です |
| 乱数 | CPU の RDRAND / RDSEED（あれば）を使います。暗号鍵の生成には使っていません（TCP の初期シーケンス番号、DHCP の xid、GPT の GUID、TPDF ディザ） |
| 検査和 | CRC32（GPT・FAT の整合性の検査）、インターネットの 1 の補数和。どちらも暗号ではありません |
| ディスクの暗号化 | ありません。BitLocker で暗号化されたパーティションには触れません（インストーラは未割り当て領域にしか書きません） |

**輸出管理について**: 上のとおり、Chrox 1.0 は暗号化の機能を持たないため、米国 EAR のカテゴリ 5 第 2 部（5D002 など）や日本の外為法の暗号に関わる規制の対象となる機能は含んでいない、というのが作者側の理解です。将来 TLS などを加えた版を公開する場合は、オープンソースとして公開される暗号ソフトウェアの扱い（EAR 734.3(b)(3)・742.15(b) の公開と通知、外為法の「公知の技術」）を、その版ごとに確認してください。**これは法的な助言ではありません。** 配布の前に、必要に応じて専門家に確認してください。

## 設計上の安全策

- **外から来るデータは信頼しない**: NIC・HD Audio・NVMe が書いた長さや位置、受信したフレーム、ディスク上の GPT・FAT は、上限つきの窓（`window`）・`#[wire]` のビュー・止まらない算術（`saturating_*` / `wrapping_*`）を通してから使います。DMA のバッファは先にローカルへ写します。
- **ファイアウォールは NIC の入口**: 受信したフレームは、どのプロトコル処理よりも前に検査されます。既定では、自分が始めた通信の答え（接続表）・自分の DHCP / ping の答え・`fw allow` で開けたポート以外の着信を捨てます。壊れた IPv4（検査和・長さ・断片）は、ファイアウォールを切っても捨てます。
- **JavaScript は既定で OFF**（タブごと）。この版には JavaScript エンジンがなく、ON にしてもスクリプトは実行されません。
- **インストーラの書き込みの柵**: デュアルブートのモードでは、書き込みを「GPT（主・予備）、ESP、新しく作る 2 つのパーティション」の範囲に限る柵を張り、それ以外への書き込みはドライバの段で断ります。開発中の試験では、この柵と試験（`tools/chrox/check_install.py`）が、実際にクラスタ番号の読み違いによる誤った書き込みを見つけています（修正済み）。
- **UEFI 起動項目**: インストーラは `Boot####`「Chrox 1.0」を足し、`BootOrder` の先頭に置くだけです。ほかの起動項目は変更・削除しません。
- **メモリ**: Fascon のコンパイル時検査（arena と世代つき Id、ヒープなし、生ポインタなし、SMP の共有データは `critical` 必須）。カーネルは NX・SMEP・SMAP・PCID を使います。IOMMU（VT-d）の設定は **未実装** です。

## 脆弱性の報告

公開の Issue ではなく、リポジトリの持ち主へ非公開で連絡してください（GitHub の「Report a vulnerability」が使える場合はそれを使ってください）。再現手順・影響する版・QEMU のコマンドラインがあると助かります。

---

## English

### Cryptography (for export-control decisions)

| Item | Chrox 1.0 |
| --- | --- |
| Encrypted communication (TLS 1.3, AES-256, hybrid PQC, WPA3) | **Not included.** The browser refuses `https://` and says so; there is no Wi-Fi driver |
| Proprietary cryptographic algorithms | **None.** Future versions will use only international standards (TLS 1.3 / RFC 8446, AES-256-GCM, X25519 + ML-KEM hybrid key exchange, WPA3-SAE) through MIT / BSD / ISC / Apache-2.0 libraries (BearSSL, mbedTLS, ...) |
| Random numbers | RDRAND / RDSEED when the CPU has them; not used for keys (TCP initial sequence numbers, DHCP xid, GPT GUIDs, TPDF dither) |
| Checksums | CRC32 (GPT and FAT integrity) and the Internet ones-complement sum; neither is cryptography |
| Disk encryption | None. BitLocker-encrypted partitions are never touched (the installer writes only to unallocated space) |

**Export control**: as listed above, Chrox 1.0 has no encryption functionality, so the authors understand that it contains
none of the functions controlled by EAR Category 5 Part 2 (5D002 and so on) or by the cryptography rules of the Japanese
Foreign Exchange and Foreign Trade Act. When a version with TLS is published, check the rules for publicly available
open-source encryption software (EAR 734.3(b)(3) and 742.15(b): publication and notification; "publicly known technology"
under the Japanese act) for that version. **This is not legal advice**; ask a professional before distributing if needed.

### Safety measures in the design

- **Nothing from outside is trusted**: lengths and positions written by the NIC, HD Audio and NVMe, received frames, and
  GPT / FAT structures on disk pass through bounded windows, `#[wire]` views and non-stopping arithmetic first; DMA buffers
  are copied out before use.
- **The firewall sits at the NIC**: every received frame is checked before any protocol code. By default inbound traffic
  passes only when it answers a connection we started, our own DHCP / ping, or a port opened with `fw allow`. Malformed
  IPv4 (checksum, length, fragments) is dropped even with the firewall off.
- **JavaScript is OFF** per tab by default. This build has no JavaScript engine: switching it on runs no script.
- **The installer write fence**: in the dual-boot mode, writes are limited to the GPT (primary and backup), the ESP and
  the two new partitions; anything else is refused at the driver. During development this fence and the host check
  (`tools/chrox/check_install.py`) caught a real misdirected write (a swapped cluster word), which was fixed.
- **UEFI boot entries**: the installer adds one `Boot####` "Chrox 1.0" entry and puts it first in `BootOrder`; no other
  entry is changed or removed.
- **Memory**: Fascon compile-time checks (arenas with generation-tagged Ids, no heap, no raw pointers, shared SMP data only
  inside `critical`). The kernel uses NX, SMEP, SMAP and PCID. IOMMU (VT-d) programming is **not implemented**.

### Reporting a vulnerability

Contact the repository owner privately instead of opening a public issue (use GitHub "Report a vulnerability" where it is
available). Steps to reproduce, the affected version and the QEMU command line help.
