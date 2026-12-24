# Chrox 1.0 設計と検証の記録

（English summary at the end）

## 1. 全体の形

```
Limine 11.4.1 ──Multiboot2──▶ bsp/pc-x86_64-limine（C: 起動・ページ表・ACPI・SMP・PCI・割り込み・フレームバッファ）
                                   │  extern "C"（整数・bool・Id だけが境界を越える）
                                   ▼
                            chrox/kernel/*.fsc（Fascon 1.0、名前順に 1 つのプログラムへ結合）
   00_main   起動・コアの役割・トレイ・自己診断        60_ime      ローマ字かな・SKK 辞書
   10_gfx    描画・CJK アトラス・テキスト              70_net      e1000(e)・IPv4・TCP・ファイアウォール（コア 2）
   20_input  i8042（キーボード・マウス）               75_browser  タブ・HTTP・HTML を文字に
   30_wm     ウィンドウ・ダーティ矩形・メニュー         80_audio    HD Audio・ビットパーフェクト・3D（コア 1）
   40_term   ターミナルとシェル                         85_hpc      並列計算（コア 3 以降）
   50_apps   モニタ・エディタ・ファイル・設定           90_storage  NVMe・GPT・FAT32・インストーラ
```

- **ISO**: `tools/build_iso.py` が Fascon → C → clang（基準は `-march=x86-64-v2`、AVX2 / AVX-512 の経路は実行時に CPUID で分岐）→ ld.lld → xorriso で、UEFI と BIOS の両方で起動するハイブリッド ISO を作ります。起動モジュールとして `font`（CJK アトラス）・`dict`（SKK 辞書）・`kernel`（自分自身の ELF）・`efi`（Limine の UEFI プログラム）・`licenses`（ライセンス文）を渡し、カーネルは `mmio asset_<名前>` の領域としてそれらを読みます（コピーなし）。インストーラはここからディスクへ書き写します。
- **コアの役割**: 0 = GUI と入力（割り込み 33 / 44）とストレージ、1 = 音声、2 = ネットワーク、3 以降 = 計算。コア間はチャネル（`chan`）と `critical` で守った `shared arena` だけでつながります。コンパイラの SMP 検査（F2601 など）は、開発中に「自己診断がコア 2 の接続表を守りなしで読む」誤りを実際に止めました（純粋関数 `fw_sanity` に分けて解決）。

## 2. BSP（C）

- Multiboot2 の情報（メモリマップ・フレームバッファ・RSDP・EFI システム表・モジュール）を読み、RAM は WB、それ以外は UC の恒等写像を 1 GiB / 2 MiB / 4 KiB ページで作ります。フレームバッファは PAT で WC。
- 64 ビットの BAR はファームウェアがとても高い番地へ置くことがあります（OVMF では NVMe が 0xC0_0000_0000）。512 GiB 以上の装置の窓は専用の仮想領域（PML4 288〜）へ写します（開発中に見つけて修正）。
- `bind_mmio` は登録した PCI の BAR の中だけを結べます（範囲外は故障として記録し、読めば 0xFF、書いても捨てられる「受け皿」を返す）。
- パニックの画面と直列ポートに、呼び出しの鎖（フレームポインタ）を出します。`--debug` でビルドすると `llvm-symbolizer` で行まで分かります。
- UEFI の起動項目: Limine はファームウェアを物理番地のまま残すので、ランタイムサービスの `GetVariable` / `SetVariable` を Microsoft x64 の呼び出し規約で直接呼びます（割り込みは止める）。`Boot####` は「Chrox 1.0」の既存項目を再利用し、なければ空き番号。`BootOrder` は先頭に足すだけで、ほかは順番も含めて保ちます。
- コマンドライン: `chrox.cores=N`、`chrox.safe=1`（1 コア）、`chrox.x2apic=1`、`chrox.quiet=1`、`chrox.selftest=1`、`chrox.installer=1`、`chrox.qemu_exit=1`（試験用）。

## 3. ネットワーク（コア 2）

- **e1000 / e1000e**: BAR0 を `bind_mmio`、記述子 32 個ずつのリングと 2 KiB のバッファ（64 KiB × 2）を `dma` に置き、割り込みなしのポーリング（2 ms の刻み）。受信の長さは 2048 で切り、まずローカルへ写してから見ます。
- **プロトコル**: ARP（16 項目の表、答え待ちのフレームを 4 つまで保留して答えが来たら送る）、IPv4（断片は捨てる）、ICMP エコー、UDP、DHCP（DISCOVER → OFFER → REQUEST → ACK、再送 6 回）、DNS（A レコード、圧縮名を安全に飛ばす）、TCP（HTTP/1.1 の 1 本の接続、順番どおりのデータだけ受け取る、SYN の再送、20 秒で打ち切り）。
- **ファイアウォール**: 受信直後・プロトコル処理の前に検査。① `fw_sanity`（形の検査、arena に触れない純粋関数）② 自分が送った通信の接続表（5 分で消える）③ `fw allow` で開けたポート ④ ping への応答の可否。数え方は「通過・未承諾・不正・ping」。
- 検証: QEMU の user ネットワークで DHCP（10.0.2.15）、ping（ARP の保留で 1 発目から成功）、DNS、ホスト上の HTTP サーバからの取得（620 バイト、UTF-8 の日本語を表示）、ホストからの `hostfwd` による未承諾の接続が `dropped 2 (unsolicited 2)` になることを確認。

## 4. 音声（コア 1）

- **HD Audio**: レジスタは幅どおりに読み書きするため自然な整列の構造体で `bind_mmio`。コントローラのリセット → CORB / RIRB（使えなければ即値の命令）→ コーデックの関数グループと部品を数え、出力ピン（ライン出力・ヘッドホン > スピーカー）から DAC までを深さ優先で探します（ミキサー・セレクタ経由も可、デジタルは除外）。道の上のアンプはすべて 0 dB（ゲイン = オフセット）、ミキサーの他の入力は消音。
- **再生**: 256 KiB の環状バッファを BDL 8 項目で回し、DMA の位置（LPIB、信頼しない）より 120 ms 先まで書き足します。完了割り込みは使いません（QEMU は BCIS が立つと転送を止めるため、IOC も立てない）。
- **ビットパーフェクト**: ソースの整数 PCM をそのまま書きます。音量・リサンプル・ディザなし。コーデックが対応しないレート・ビット数は変換せず断ります。24 / 20 ビットは 32 ビットの器の上位へ寄せます。
- **3D**: Brown・Duda（1998）の構造モデル。ITD は Woodworth の式、頭の陰は 1 極 1 零のシェルフ（双一次変換）、耳介は 5 つの反射（遅延は 44.1 kHz 基準をレートで伸縮）。すべて f64、最後に音量と TPDF ディザ（±1 LSB）で丸めます。sin / cos も libm なしで自前（範囲を畳んで 20 項）。
- 検証: QEMU の `-audiodev wav,...,out.mixing-engine=off` で録った WAV を `tools/chrox/check_audio.py` で照合。`audio test 3` の xorshift32 パターン 144,000 フレームが 1 ビットも違わず一致（開発中、環状バッファの最後のフレームの右チャネルが書かれない境界条件の誤りを、この照合で見つけて修正）。`audio 3d` では、音源が左（右耳が +31 標本 = 0.65 ms 遅れ、−12 dB）→ 正面（0）→ 右（+12 dB）と動くことを確認。

## 5. ストレージとインストーラ（コア 0）

- **NVMe**: 管理キューと I/O キュー 1 本（16 項目、ポーリング）、識別（型番・容量・セクタ長 512 / 4096）、読み書きは 1 回 4 KiB まで。
- **GPT**: 見出しと項目の CRC32、範囲、予備の GPT も検査。書くときは主と予備の両方（項目 → 見出しの順）。
- **FAT32**: BPB の検査（UEFI のファームウェアと同じく 65525 クラスタ未満は壊れているとみなす）、FAT の 4 KiB 単位のキャッシュ（全コピーへ書き戻し）、空きクラスタの割り当て、ディレクトリ項目（LFN の作成と読み取り、片の境をまたぐ LFN も可）、FSInfo の更新、新しい FAT32 の作成。ディスクから読んだクラスタ番号は必ず範囲を検査し、範囲外はディスクの外の番地になって書けません。
- **書き込みの柵**: デュアルブートでは、GPT（主・予備）・ESP・新しい 2 つのパーティション以外への書き込みをドライバの段で断ります。
- 検証（`tools/chrox/make_test_disk.sh` で作る Windows 風の 4 GiB ディスク: ESP 100 MiB〔bootmgfw.efi・BCD・BOOTX64.EFI・ubuntu/shimx64.efi のダミー〕、MSR 16 MiB、Windows 1.5 GiB〔乱数で埋めた〕、空き 2.4 GiB）:
  - `sgdisk -v` で問題なし、既存 3 つのパーティションは GPT 上も中身も 1 バイトも変わらず、ESP は `fsck.fat` で問題なし、ESP の既存ファイルはすべて同じ、`\EFI\chrox\BOOTX64.EFI` は Limine、`limine.conf` は新しいシステムパーティションの GUID を指し、Windows と ubuntu の項目も入る、システムパーティションは `fsck.fat` で問題なしで `/boot/chrox.elf` はビルドしたものと同じ（`tools/chrox/check_install.py`）。
  - その後 CD なし・同じ UEFI 変数で起動すると、ファームウェアが `Boot0004 "Chrox 1.0"` → `\EFI\chrox\BOOTX64.EFI` → GUID でシステムパーティションからカーネルとモジュール → デスクトップ、まで進むことを確認。
  - 開発中、この試験は「ディレクトリ項目のクラスタ番号の上位・下位の取り違え」による Windows パーティションへの誤った書き込み（1 セクタ）を見つけました。修正したうえで、同種の誤りが二度と外へ出ないよう書き込みの柵を加えています。
  - ディスク全体のモードも、空の 2 GiB ディスクに対して `sgdisk -v`・`fsck.fat`・中身の一致を確認し、起動項目のない新しい UEFI 変数でも `\EFI\BOOT\BOOTX64.EFI` から起動することを確認。

## 6. ブラウザ

- タブは `shared arena tabs: Tab[8]` の要素。ページはコア 2 の TCP で取り、16 KiB で打ち切ります。状態行・ヘッダ（`Content-Type`、`Transfer-Encoding: chunked`）を解釈し、HTML は小さな状態機械で文字・見出し・段落・箇条書き・リンク・文字参照（`&amp;`・`&#x41;` など）だけにします。`<script>` と `<style>` は中身ごと飛ばし、スクリプトの数だけ状態行に出します（[JS: OFF] が既定。この版にはエンジンがなく、ON にしても実行しません）。
- 相対リンクの解決、戻る、タブの追加・切り替え・閉じる、PgUp / PgDn。`https://` と YouTube は、理由を書いたページを出して断ります。

## 7. 自己診断（`chrox.selftest=1`、12 項目）

世代タグ（解放した Id は None）、かな漢字変換（にほんご → 日本語）、全コアの稼働、RAM ファイル、CRC32 の既知の値、f64 の sin / cos、TPDF ディザの範囲と飽和、HD Audio の形式の語、IPv4 の検査和、ファイアウォールの形の検査、GPT の GUID の文字の形、HTML（文字参照・スクリプトを数えて実行しない・リンク）。QEMU で 12 / 12 成功。

## 8. Fascon 1.0 本体の確認

- コンパイラとランタイムは変更していません（作者が保守する部分のため）。`tests/run_tests.py --qemu` は 399 passed / 3 failed で、配布物そのままと同じ結果です（失敗の 3 つは配布物にもともとあるもの: 辞書の項目数 227 と 169 の食い違い ×2、`fascon explain` の手順が欠けている 10 ファイル）。`tools/compare_c.py` は gc_arena を使わない全プログラムで SAME。
- **見つけたコンパイラの不具合（報告）**: 入れ子の配列の繰り返しリテラル `[[0; N]; M]` から正しくない C が出ます。
  - `struct T { hist: [[u8; 4]; 2], n: u32 }` に `T { hist: [[0; 4]; 2], n: 1 }` → `.hist = { _arr1, _arr1 }`（バイトの場所へポインタが入る。GCC では警告だけで通り、値が壊れる）。
  - `lines: [[u8; 192]; 240]` → `_arr2[_i] = _arr3;`（配列への代入で C のコンパイルエラー）。
  - Chrox では平らな配列（`lines: [u8; 46080]` を `li * 192 + k` で引く）で回避しています。

## 9. 未実装と今後

TLS 1.3 + ハイブリッド PQC（BearSSL / mbedTLS 経由）、QuickJS、CSS と画像、動画（dav1d / libopus）、GPU ドライバ、Wi-Fi / Bluetooth（`tools/chrox/chrox-fetch-firmware.py` は用意済みで一覧は空）、xHCI（USB）、AHCI、IOMMU、Wine、Windows 用の `chrox-installer.exe`（NTFS の縮小・イメージの展開・ESP への Limine・NVRAM 登録・アンインストール）。Windows からの導入は現在、「ディスクの管理でボリュームを縮小 → ISO を USB メモリへ書く → 起動メニューの installer → `install dualboot yes`」で行えます（ESP と NVRAM の処理は Chrox のインストーラが行います）。

---

## English summary

Chrox 1.0 boots with Limine 11.4.1 (UEFI and BIOS) through Multiboot2 into a C BSP and a kernel written in Fascon 1.0,
with one role per core (0 desktop, input and storage; 1 audio; 2 network; 3+ computing). Verified in QEMU: SMP, the
Japanese desktop and input, e1000 / e1000e with ARP, IPv4, ICMP, UDP, DHCP, DNS, TCP and a stateful firewall at the NIC,
HD Audio with a byte-exact bit-perfect path and a 3D path (structural HRTF in f64 with TPDF dither), NVMe with GPT and
FAT32, and a two-mode installer (non-destructive dual boot behind a write fence, or the whole disk) that registers a UEFI
boot entry; installed disks were checked byte for byte with host tools and booted on their own. The Fascon compiler and
runtime were not changed (399 / 3 test results and `compare_c.py` identical to the release); one compiler bug was found
and is reported above (nested array repeat literals). Not implemented: TLS, JavaScript engine, CSS / images / video, GPU,
Wi-Fi / Bluetooth, USB, AHCI, IOMMU, Wine and the Windows installer `.exe`.
