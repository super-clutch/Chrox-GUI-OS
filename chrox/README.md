# Chrox 1.0

**日本語** | [English](#english)

Chrox（クロックス）は、カーネルからデスクトップまでを **Fascon 1.0** で書いた PC 用 OS です。起動は Limine 11.4.1（UEFI・レガシー BIOS 両対応のハイブリッド ISO）、カーネルは Multiboot2 で起動し、CPU のコアごとに役割を分けて動きます。

| コア | 役割 |
| --- | --- |
| 0 | デスクトップ（ウィンドウ・ダーティ矩形の転送）、キーボード・マウス、日本語入力、ストレージとインストーラ |
| 1 | 音声（Intel HD Audio、ビットパーフェクト / 3D） |
| 2 | ネットワーク（e1000 / e1000e、IPv4、NIC の入口のファイアウォール） |
| 3 以降 | 計算（`hpc bench`・`hpc mandel` の並列ジョブ） |

![Chrox のデスクトップ](../docs/images/chrox-desktop.png)

## 状態（正直な一覧）

「検証済み」は QEMU（q35、SeaBIOS / OVMF）で動かして確かめたものです。実機では未検証です。

| 分野 | 状態 | 内容 |
| --- | --- | --- |
| 起動 | ✅ 検証済み | Limine 11.4.1、UEFI と BIOS（CD / ISO）。BIOS で USB メモリから起動するには `limine bios-install` が必要（下記） |
| CPU・メモリ | ✅ 検証済み | CPUID（AVX2・FMA3・AVX-VNNI・AVX-512・AES-NI・SHA・RDRAND・RDSEED）、XSAVE、PAT の WC フレームバッファ、NX・SMEP・SMAP・PCID・1 GiB ページ、ACPI MADT による SMP（最大 64 コア、INIT-SIPI-SIPI、x2APIC）、MSI / MSI-X。`chrox.cores=N`・`chrox.safe=1` |
| デスクトップ | ✅ 検証済み | ウィンドウ・タスクバー・スタートメニュー・トレイ時計、AVX2 / AVX-512 の転送、Noto Sans Mono CJK の日本語表示 |
| 日本語入力 | ✅ 検証済み | ローマ字 → かな、SKK 形式の辞書でかな漢字変換（半角/全角キー、US 配列は Alt+` か Ctrl+Space） |
| アプリ | ✅ 検証済み | ターミナル、システムモニタ、テキストエディタ、ファイル（RAM）、ネットワーク、ブラウザ、設定、インストーラ、バージョン情報 |
| ネットワーク | ✅ 検証済み | Intel e1000 / e1000e（82540EM・82545EM・82574L ほか）、ARP・IPv4・ICMP・UDP・DHCP・DNS・TCP（HTTP/1.1 クライアント）、ステートフル・ファイアウォール（外から勝手に来た接続は既定で拒否） |
| 音声 | ✅ 検証済み | Intel HD Audio（CORB/RIRB、コーデックの出力経路の自動探索）。ビットパーフェクト（WAV に録って 144,000 フレームが完全一致）、3D（Brown・Duda の構造 HRTF、f64 DSP、TPDF ディザ。左右差 ±12 dB・±0.65 ms を確認） |
| ストレージ | ✅ 検証済み | NVMe、GPT（主・予備とも CRC32 検査）、FAT32 の読み書き（長いファイル名つき） |
| インストーラ | ✅ 検証済み | ①デュアルブート（非破壊）②ディスク全体。UEFI 起動項目（NVRAM）の登録。下記「インストール」 |
| ブラウザ | ⚠️ 一部 | タブ、http:// のページを文字・見出し・箇条書き・リンクで表示、[JS: OFF] がタブごとの既定。CSS・画像はなし |
| 未実装 | ❌ | TLS 1.3 / PQC（`https://` は断ります）、JavaScript エンジン（QuickJS は未同梱）、YouTube・動画、GPU ドライバ（ファームウェアのフレームバッファを使用）、Wi-Fi・Bluetooth、USB（xHCI）、AHCI / SATA、IOMMU、Wine、Windows 用インストーラ（`.exe`） |

**実機での注意**: キーボードとマウスは PS/2（i8042）だけです。ノート PC の内蔵キーボードの多くは PS/2 互換で動きますが、USB キーボード・マウスはファームウェアの互換機能がなければ動きません（xHCI ドライバは未実装）。ネットワークは e1000 / e1000e だけ、ディスクは NVMe だけです。

## すぐ試す（QEMU）

```sh
python3 tools/build_iso.py --profile oss-public           # → build/chrox-oss.iso
qemu-system-x86_64 -M q35 -cpu max -m 2G -smp 4 -cdrom build/chrox-oss.iso \
  -nic user,model=e1000 -device intel-hda -device hda-output
```

UEFI で試すときは OVMF を足します（例: `-drive if=pflash,format=raw,readonly=on,file=/usr/share/OVMF/OVMF_CODE_4M.fd -drive if=pflash,format=raw,file=vars.fd`）。インストーラを試すときは NVMe の仮想ディスクを足します（`-drive file=disk.img,if=none,id=d0 -device nvme,serial=1,drive=d0`）。

## ビルド

必要なもの: Python 3、clang と ld.lld（x86_64 の ELF を作れるもの）、xorriso、Fascon 1.0 のコンパイラ（このリポジトリの `target/release/fascon`、または配布物の `fascon` / `fascon.exe`）。Limine 11.4.1 の公式バイナリは `tools/chrox/limine-pins.json` の SHA-256 で検査されます。

```sh
python3 tools/build_iso.py --profile oss-public   # 公開用: 自由に再配布できるものだけ
python3 tools/build_iso.py --profile personal     # 自分用: 同じ中身 + 自分で置いた追加の資産
```

- 日本語フォントは Debian / Ubuntu の fonts-noto-cjk パッケージ（SHA-256 固定）から `tools/chrox/mkfont_cjk.py` で作ります。手元に `NotoSansCJK-Regular.ttc` があればそれを使います（`--offline`）。
- **Windows で**: WSL2（Ubuntu）の中で上のコマンドを使うのがいちばん確実です。Fascon の VS Code 拡張（VSIX）に入っている `fascon.exe` でカーネルを C に変換することもできますが、ISO を作る xorriso と ld.lld は WSL2 か MSYS2 で用意してください。
- **BIOS の PC で USB メモリから起動する場合**: Limine の `limine bios-install build/chrox-oss.iso` を一度実行してください（Limine の公式リリースに入っているホスト用の道具です。この環境では実行していません）。UEFI の PC と、CD / ISO としての BIOS 起動には不要です。

USB メモリへの書き込みは Rufus（DD モード）・balenaEtcher・`dd` などで行えます。

## インストール

起動メニューの「Chrox 1.0 (installer)」、デスクトップの「Install」、またはターミナルから使います。書き込む前に、何をするかを必ず表示します（`install` で計画だけを表示）。

### ① デュアルブート（非破壊）

```
install dualboot yes
```

- 既存のパーティション（Windows・Linux）と ESP の既存ファイルには **一切触れません**。
- GPT の空き項目に「Chrox system」（FAT32、300 MiB〜1 GiB）と「Chrox data」を足し、**未割り当ての領域だけ** に作ります。
- ESP には空きクラスタだけを使って `\EFI\chrox\BOOTX64.EFI`（Limine）と `limine.conf` を足します。
- UEFI の起動項目「Chrox 1.0」を足して `BootOrder` の先頭に置きます（ほかの項目は変えません）。起動すると Limine のメニューに Chrox・Windows Boot Manager・ESP に見つかった Linux（ubuntu / debian / fedora / opensuse / arch の shim か GRUB）が並びます。
- 書き込みは「GPT・ESP・新しい 2 つのパーティション」以外へ出られないよう、ドライバの段で柵を張っています。
- 空きが 364 MiB 未満なら何もしません。Windows の場合は先に「ディスクの管理」→ 対象のボリュームを右クリック →「ボリュームの縮小」で空きを作ってください（BitLocker が有効なら、Windows 側で回復キーを控え、必要に応じて一時停止してから）。

### ② ディスク全体（消去）

```
install clean ERASE
```

保護 MBR と新しい GPT（ESP 128 MiB〔4K セクタのディスクは 260 MiB〕・Chrox system・Chrox data）を作り、ディスクの中身をすべて消します。`\EFI\BOOT\BOOTX64.EFI` に置くので、起動項目がなくてもそのディスクから起動できます。インストーラの画面では、赤いボタンを 6 秒以内に 2 回押したときだけ実行します。

### 対応している範囲

NVMe のディスクだけです（AHCI / SATA・USB ストレージは未対応）。デュアルブートは UEFI と GPT のディスクが前提です。ESP は FAT32 である必要があります。

## 使い方の早見表

| 操作 | キー / コマンド |
| --- | --- |
| 日本語入力の切り替え | 半角/全角、US 配列は Alt+` か Ctrl+Space（`kbd us` / `kbd jis` で配列を変更） |
| アプリを開く | 左のアイコンをクリック、スタートメニュー、Ctrl+Alt+T（ターミナル）など |
| ネットワーク | `net`、`dhcp`、`ping 10.0.2.2 3`、`dns example.com`、`http example.com /`、`fw`、`fw allow 8080` |
| 音声 | `audio`、`audio tone 440 2`、`audio test 3`、`audio 3d 8`、`audio mode bitperfect` / `audio mode 3d`、`audio rate 96000` |
| ディスク | `disk`、`install`、`install dualboot yes`、`install clean ERASE` |
| そのほか | `help`、`cpu`、`pci`、`hpc bench`、`selftest`、`shutdown` |

## 試験

```sh
python3 tests/run_tests.py target/release/fascon --qemu        # Fascon 本体（変更なし: 399 passed / 3 failed は配布物のまま）
python3 tools/compare_c.py                                      # 生成 C の比較（gc_arena 以外はすべて SAME）
python3 tools/build_iso.py --out build/chrox-test.iso --cmdline "chrox.qemu_exit=1 chrox.selftest=1" --timeout 0
python3 tools/chrox/qemu_run.py --iso build/chrox-test.iso --step wait:CHROX-SELFTEST   # 12 項目の自己診断
tools/chrox/make_test_disk.sh win.img 4096                      # Windows 風の試験ディスク
python3 tools/chrox/check_install.py dual before.img win.img build/chrox-oss-public   # インストール後の検査
python3 tools/chrox/check_audio.py test out.wav 3 48000         # ビットパーフェクトの照合
```

詳しい設計と検証の記録は [docs/CHROX-1.0.ja.md](../docs/CHROX-1.0.ja.md) にあります。

## ライセンス

Chrox は Apache License 2.0（`LICENSE-APACHE`）、貢献は DCO（`DCO.md`）です。同梱する第三者の部品（Limine = BSD-2-Clause、Noto Sans Mono CJK = SIL OFL 1.1 など）は `THIRD_PARTY_NOTICES.md` を、暗号と輸出管理については `SECURITY.md` を見てください。GPL / LGPL のコードは含みません。

---

## English

Chrox is a PC operating system whose kernel and desktop are written in **Fascon 1.0**. Limine 11.4.1 boots it (a hybrid
UEFI + legacy BIOS ISO) through Multiboot2, and each CPU core has a role: core 0 desktop, input, Japanese input, storage
and installer; core 1 audio; core 2 networking; cores 3 and up parallel computing.

### Status

"Verified" means run and checked in QEMU (q35, SeaBIOS / OVMF); nothing has been tried on real hardware yet.

- ✅ Boot (UEFI and BIOS from CD / ISO), CPU features, PAT write-combining framebuffer, NX / SMEP / SMAP / PCID, SMP up to
  64 cores through the ACPI MADT (INIT-SIPI-SIPI, x2APIC), MSI / MSI-X, `chrox.cores=N`, `chrox.safe=1`.
- ✅ Desktop with Japanese text (Noto Sans Mono CJK atlas) and kana-kanji input (SKK-format dictionary).
- ✅ Networking: Intel e1000 / e1000e, ARP, IPv4, ICMP, UDP, DHCP, DNS, TCP (HTTP/1.1 client), a stateful firewall at the
  NIC that drops unsolicited inbound traffic by default.
- ✅ Audio: Intel HD Audio; bit-perfect output (a WAV capture matched 144,000 frames exactly) and 3D output (Brown-Duda
  structural HRTF in f64 with TPDF dither; ±12 dB and ±0.65 ms between the ears measured).
- ✅ Storage: NVMe, GPT (primary and backup checked by CRC32), FAT32 read and write with long names.
- ✅ Installer: (1) non-destructive dual boot into unallocated space, Limine added to the existing ESP in free clusters,
  a UEFI boot entry "Chrox 1.0" put first in BootOrder, a Limine menu with Chrox, Windows and Linux loaders found on the
  ESP, and a write fence that keeps every write inside the GPT, the ESP and the new partitions; (2) whole disk (erase).
  Both were checked byte for byte on disk images and booted from the disk afterwards.
- ⚠️ Browser: tabs, http:// pages as text with headings, lists and links, [JS: OFF] per tab; no CSS or images.
- ❌ Not implemented: TLS 1.3 / PQC (`https://` is refused), a JavaScript engine (QuickJS is not bundled), YouTube and
  video, GPU drivers (the firmware framebuffer is used), Wi-Fi and Bluetooth, USB (xHCI), AHCI / SATA, IOMMU, Wine, the
  Windows installer `.exe`.

On real hardware: keyboard and mouse are PS/2 (i8042) only; USB keyboards work only when the firmware emulates PS/2. The
only network cards are e1000 / e1000e and the only disks NVMe.

### Build and run

```sh
python3 tools/build_iso.py --profile oss-public   # build/chrox-oss.iso
python3 tools/build_iso.py --profile personal     # build/chrox-personal.iso
qemu-system-x86_64 -M q35 -cpu max -m 2G -smp 4 -cdrom build/chrox-oss.iso -nic user,model=e1000 \
  -device intel-hda -device hda-output
```

Needs Python 3, clang and ld.lld, xorriso and the Fascon 1.0 compiler. On Windows use WSL2 (Ubuntu). To boot a USB stick
on a legacy-BIOS PC, run Limine's own `limine bios-install` on the ISO once (not needed for UEFI).

### Install

`install` shows the plan; `install dualboot yes` installs next to Windows / Linux without touching them (make room first
with Windows Disk Management, "Shrink Volume"); `install clean ERASE` uses the whole disk. The Installer app offers the
same two modes (the erase button has to be pressed twice within 6 seconds).

### License

Apache License 2.0 with DCO sign-off. Third-party parts (Limine BSD-2-Clause, Noto Sans Mono CJK SIL OFL 1.1, ...) are
listed in `THIRD_PARTY_NOTICES.md`; cryptography and export control in `SECURITY.md`. No GPL / LGPL code is included.
