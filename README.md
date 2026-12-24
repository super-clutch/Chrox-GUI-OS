# Chrox 1.0

**日本語** | [English](#english)

Chrox（クロックス）は、カーネルからデスクトップまでを **Fascon 1.0** で書いた、x86_64 の PC 用 OS です。UEFI とレガシー BIOS
の両方で起動するハイブリッド ISO として作り、CPU のコアごとに役割を分けて動きます。日本語の表示と入力ができるデスクトップ、
ネットワーク、音声、そして Windows と並べて入れられる NVMe へのインストーラを備えています。

![Chrox のデスクトップ](docs/images/chrox-desktop.png)

> 版の名前は **Chrox 1.0** で固定です。動作は QEMU（q35、SeaBIOS / OVMF）で確かめています。実機では未確認です。

## 目次

- [特長](#特長)
- [この版で増えたこと](#この版で増えたこと)
- [状態](#状態)
- [すぐ試す](#すぐ試す)
- [使い方の早見表](#使い方の早見表)
- [カスタマイズとセキュリティ権限](#カスタマイズとセキュリティ権限)
- [インストール](#インストール)
- [しくみ](#しくみ)
- [ビルド](#ビルド)
- [試験](#試験)
- [ライセンス](#ライセンス)

## 特長

- **Fascon 1.0 で書いた OS**: カーネル・デスクトップ・アプリ・ドライバ（ネットワーク・音声・NVMe）は、ライフタイム注釈のない
  Rust 風の言語 Fascon で書かれています。メモリ安全性はコンパイル時に検査され、`unsafe` と生ポインタはありません。データは固定の
  arena に置き、世代つきの Id で指すので、解放したものを指す Id は使えません。整数のあふれも検出します。ハードウェアに直接触る
  最小の部分（BSP）だけが C とアセンブリです。
- **コアごとの役割**: コアの間はチャネルと守られた共有領域だけでつながり、Fascon コンパイラのマルチコア検査が守りのない読み書きを
  止めます。

  | コア | 役割 |
  | --- | --- |
  | 0 | デスクトップ（ウィンドウ・ダーティ矩形の転送）、キーボード・マウス、日本語入力、ストレージとインストーラ |
  | 1 | 音声（Intel HD Audio、ビットパーフェクト / 3D） |
  | 2 | ネットワーク（e1000 / e1000e、IPv4、NIC の入口のファイアウォール） |
  | 3 以降 | 計算（`hpc bench`・`hpc mandel` の並列ジョブ） |

- **日本語**: Noto Sans Mono CJK の文字と、ローマ字かな・SKK 形式の辞書によるかな漢字変換。デスクトップの表示言語は English と
  日本語を切り替えられます。
- **安全側の既定**: ファイアウォールは既定でオン（外から勝手に来た接続は拒否）、JavaScript エンジンなし、TLS なしの HTTPS は拒否。
  セキュリティを弱める変更には管理者の許可が必要です。
- **こわさないインストーラ**: Windows や Linux の入ったディスクの空き領域にだけ書き、既存のパーティションと ESP の既存ファイルには
  触れません。書き込みはドライバの段の「柵」で決まった範囲の中に閉じ込めています。

## この版で増えたこと

2026 年 12 月の追加です（版の名前は 1.0 のまま）。

| 機能 | 内容 |
| --- | --- |
| ショートカットの設定 | 16 の動作のキーを、設定の画面（「変更」を押してからキーを押す）か `keys` コマンドで変えられます。アプリと IME が使うキー、修飾キーなしのキー、ほかの動作と重なるキーは断ります。Super キーに対応（単独で押すとスタートメニュー） |
| ウィンドウの最大化 | タイトルバーのボタン・ダブルクリック・Super+↑ で最大化と元に戻す。Super+← / → と画面の端へのドラッグで左右の半分。最大化したウィンドウを引くと元の大きさに戻ります。ターミナルはそのときの幅で折り返し直します |
| アプリの削除 | テキストエディタとインストーラを削除・復元できます（管理者の許可が必要）。ブラウザとシステムのアプリは削除できません |
| システムのカスタマイズ | 表示言語・アクセントの色（6 色）・壁紙（6 種）・アイコン・時計（12 / 24 時間制）・ポインタの速さ・ダブルクリックの間隔。セキュリティの権限を守ることが前提で、弱める変更は管理者の許可（PIN か確認コード）が必要です。設定はインストール先のディスクに保存します |

自己診断は 12 項目から 19 項目に増え、QEMU で 19 / 19 成功しています。

## 状態

「検証済み」は QEMU で動かして確かめたものです。

| 分野 | 状態 | 内容 |
| --- | --- | --- |
| 起動 | ✅ 検証済み | Limine 11.4.1、UEFI と BIOS（CD / ISO）。BIOS で USB メモリから起動するには `limine bios-install` が必要（[ビルド](#ビルド)） |
| CPU・メモリ | ✅ 検証済み | CPUID（AVX2・FMA3・AVX-VNNI・AVX-512・AES-NI・SHA・RDRAND・RDSEED）、XSAVE、PAT の WC フレームバッファ、NX・SMEP・SMAP・PCID・1 GiB ページ、ACPI MADT による SMP（最大 64 コア、INIT-SIPI-SIPI、x2APIC）、MSI / MSI-X。`chrox.cores=N`・`chrox.safe=1` |
| デスクトップ | ✅ 検証済み | ウィンドウ（最大化・左右の半分・元に戻す）・タスクバー・スタートメニュー・トレイ時計、AVX2 / AVX-512 の転送、日本語表示 |
| カスタマイズ | ✅ 検証済み | 表示言語・色・壁紙・アイコン・時計・ポインタ・ダブルクリック、ショートカット 16 動作。Chrox data パーティションへ保存 |
| アプリの削除 | ✅ 検証済み | テキストエディタとインストーラを削除・復元（管理者）。ブラウザとシステムのアプリ（ターミナル・システムモニタ・ファイル・設定・ネットワーク・Chrox について）は削除できない |
| 権限の保護 | ✅ 検証済み | 弱める変更は、カーネルが最前面に描く確認ダイアログで管理者の許可。PIN（塩つき SHA-256 × 4096 回、5 回の誤りで 30 秒〜15 分待機、再起動しても解除されない）か、PIN 未設定なら 4 桁の確認コード。自動ロック（1 / 5 / 15 分）と監査ログ |
| 日本語入力 | ✅ 検証済み | ローマ字 → かな、SKK 形式の辞書でかな漢字変換（半角/全角キー、US 配列は Alt+` か Ctrl+Space） |
| アプリ | ✅ 検証済み | ターミナル、システムモニタ、テキストエディタ、ファイル（RAM）、ネットワーク、ブラウザ、設定、インストーラ、Chrox について |
| ネットワーク | ✅ 検証済み | Intel e1000 / e1000e（82540EM・82545EM・82574L ほか）、ARP・IPv4・ICMP・UDP・DHCP・DNS・TCP（HTTP/1.1 クライアント）、ステートフル・ファイアウォール |
| 音声 | ✅ 検証済み | Intel HD Audio。ビットパーフェクト（WAV に録った 144,000 フレームが完全一致）、3D（Brown・Duda の構造 HRTF、f64 の処理、TPDF ディザ。左右差 ±12 dB・±0.65 ms を確認） |
| ストレージ | ✅ 検証済み | NVMe、GPT（主・予備とも CRC32 検査）、FAT32 の読み書き（長いファイル名つき） |
| インストーラ | ✅ 検証済み | ① デュアルブート（非破壊）② ディスク全体。UEFI 起動項目（NVRAM）の登録 |
| ブラウザ | ⚠️ 一部 | タブ、http:// のページを文字・見出し・箇条書き・リンクで表示、[JS: OFF] がタブごとの既定。CSS・画像はなし |
| 未実装 | ❌ | TLS 1.3 / PQC（`https://` は断ります）、JavaScript エンジン（QuickJS は未同梱）、動画、GPU ドライバ（ファームウェアのフレームバッファを使用）、Wi-Fi・Bluetooth、USB（xHCI）、AHCI / SATA、IOMMU、Wine、Windows 用インストーラ（`.exe`） |

**実機での注意**: キーボードとマウスは PS/2（i8042）だけです。ノート PC の内蔵キーボードの多くは PS/2 互換で動きますが、USB の
キーボード・マウスはファームウェアの互換機能がなければ動きません（xHCI ドライバは未実装）。ネットワークは e1000 / e1000e だけ、
ディスクは NVMe だけです。

## すぐ試す

1. **ISO を用意する**: Releases に公開してあれば `chrox-oss.iso` と `chrox-oss.iso.sha256` をダウンロードします。なければ
   [ビルド](#ビルド)で作ります。
2. **壊れていないか確かめる**: Windows の PowerShell では `Get-FileHash .\chrox-oss.iso -Algorithm SHA256` の値が
   `.sha256` の中の値と同じなら OK（大文字と小文字の違いは気にしない）。Linux / WSL では `sha256sum -c chrox-oss.iso.sha256`。
3. **QEMU で起動する**:

   ```sh
   qemu-system-x86_64 -M q35 -cpu max -m 2G -smp 4 -cdrom chrox-oss.iso \
     -nic user,model=e1000 -device intel-hda -device hda-output
   ```

   UEFI で試すときは OVMF を足します（例: `-drive if=pflash,format=raw,readonly=on,file=/usr/share/OVMF/OVMF_CODE_4M.fd
   -drive if=pflash,format=raw,file=vars.fd`）。インストーラを試すときは NVMe の仮想ディスクを足します
   （`-drive file=disk.img,if=none,id=d0 -device nvme,serial=1,drive=d0`）。
4. **USB メモリで実機へ**: Rufus（DD モード）・balenaEtcher・`dd` などで書き込みます。

## 使い方の早見表

| 操作 | キー / コマンド |
| --- | --- |
| アプリを開く | 左のアイコンをクリック、スタートメニュー（Super キー）、Ctrl+Alt+T / M / E / F / B / S / N（ターミナル・モニタ・エディタ・ファイル・ブラウザ・設定・ネットワーク） |
| ウィンドウ | タイトルバーの □ かダブルクリックで最大化・元に戻す、Super+↑ 最大化、Super+← / → 左右の半分、Super+↓ 元に戻す・最小化、Super+D デスクトップ、Alt+Tab 次のウィンドウ、Alt+F4 閉じる、画面の上・左・右の端へドラッグ、`win max` / `win restore` |
| 日本語入力の切り替え | 半角/全角、US 配列は Alt+` か Ctrl+Space（`kbd us` / `kbd jis` で配列を変更） |
| ショートカット | 設定 → ショートカット（「変更」を押してからキーを押す。Esc で取り消し、Backspace で「なし」）、`keys`、`keys set maximize super+up`、`keys reset all` |
| カスタマイズ | 設定 → 外観、`theme lang ja`、`theme accent teal`、`theme wallpaper ocean`、`theme clock 12`、`theme mouse 3` |
| アプリの削除 | 設定 → アプリ、`apps`、`apps remove editor`、`apps restore editor`（管理者の許可） |
| 管理者 | 設定 → セキュリティ、`admin`、`admin unlock`、`admin pin`、`admin lock`（Super+L）、`admin log`、`config`、`config save` |
| ネットワーク | `net`、`dhcp`、`ping 10.0.2.2 3`、`dns example.com`、`http example.com /`、`fw`、`fw allow 8080` |
| 音声 | `audio`、`audio tone 440 2`、`audio test 3`、`audio 3d 8`、`audio mode bitperfect` / `audio mode 3d`、`audio rate 96000` |
| ディスク | `disk`、`install`、`install dualboot yes`、`install clean ERASE` |
| そのほか | `help`、`cpu`、`pci`、`hpc bench`、`selftest`、`shutdown` |

## カスタマイズとセキュリティ権限

設定アプリ（Ctrl+Alt+S）は「一般・外観・ショートカット・アプリ・セキュリティ」の 5 ページです。カスタマイズは、セキュリティの
権限を守ることを前提に作っています。

![設定アプリの外観のページ（日本語表示）](docs/images/chrox-settings.png)

![管理者の許可のダイアログ（カーネルが最前面に描き、キーボードとマウスだけが答えられる）](docs/images/chrox-admin-prompt.png)

- **誰でもすぐ変えられるもの**: 表示言語・色・壁紙・アイコン・時計・ポインタ・ダブルクリック・キー配列・ショートカット。
  セキュリティを強める変更（ファイアウォールをオン、ポートを閉じる、ping に応答しない）も許可なしですぐ反映されます。
- **管理者の許可が必要なもの**: ファイアウォールのオフ、受信ポートの許可、ping への応答、アプリの削除と復元、管理者 PIN と
  自動ロックの変更、設定の初期化、PIN を設定したあとのインストーラ。
- **許可の出し方**: カーネルが画面の最前面に確認ダイアログを描き、ほかの操作を止めます。答えられるのはキーボードとマウスだけで、
  アプリや Web ページからは答えられません。PIN を設定していれば PIN を、未設定なら画面に出る 4 桁のコードを入力します。許可すると
  自動ロックの時間（既定 5 分）だけ管理者モードになり、タスクバーに残り時間が出ます。Super+L かそのバッジのクリックで、いつでも
  終えられます。
- **PIN の保存**: PIN そのものは保存しません。16 バイトの乱数の「塩」と、SHA-256 を 4096 回重ねた要約だけを保存し、比較は定数
  時間です。5 回続けて間違えると 30 秒から倍々に最大 15 分まで待たせます。間違えた回数も保存するので、再起動しても待ち時間は
  解除されません。
- **カスタマイズでは変えられないもの**: NX / SMEP / SMAP、壊れたフレームの破棄、インストーラの書き込みの柵、JavaScript エンジン
  なし、TLS なしの HTTPS の拒否。
- **保存先**: インストールしたディスクの Chrox data パーティションの先頭 1 MiB（インストーラが予約した場所）に、CRC32 つきの記録を
  2 か所（A / B）交互に書きます。書く前にパーティションと見出しを確かめ直し、書き込みの柵でその 4 KiB の外へは書けません。
  ライブ起動（Chrox data なし）では RAM の中だけで、再起動で既定に戻ります。ファイアウォールのオフ・開けたポート・ping への応答・
  管理者モードは保存せず、起動のたびに安全な既定（ファイアウォールはオン）に戻ります。
- **アプリの削除**: Chrox のアプリはカーネルに組み込まれているので、削除とは「デスクトップ・メニュー・`open`・ショートカットから
  消し、起動できなくする」ことです。コードは残るので、設定 → アプリからいつでも元に戻せます。起動メニューの
  「Chrox 1.0 (installer)」で起動したときは、削除していてもその起動の間だけインストーラを使えます。

## インストール

起動メニューの「Chrox 1.0 (installer)」、デスクトップの「Install」、またはターミナルから使います。書き込む前に、何をするかを必ず
表示します（`install` で計画だけを表示）。管理者 PIN を設定している場合は、実行の前に許可を求めます。

### ① デュアルブート（非破壊）

```
install dualboot yes
```

- 既存のパーティション（Windows・Linux）と ESP の既存ファイルには **一切触れません**。
- GPT の空き項目に「Chrox system」（FAT32、300 MiB〜1 GiB）と「Chrox data」を足し、**未割り当ての領域だけ** に作ります。
- ESP には空きクラスタだけを使って `\EFI\chrox\BOOTX64.EFI`（Limine）と `limine.conf` を足します。
- UEFI の起動項目「Chrox 1.0」を足して `BootOrder` の先頭に置きます（ほかの項目は変えません）。起動すると Limine のメニューに
  Chrox・Windows Boot Manager・ESP に見つかった Linux（ubuntu / debian / fedora / opensuse / arch の shim か GRUB）が並びます。
- 書き込みは「GPT・ESP・新しい 2 つのパーティション」以外へ出られないよう、ドライバの段で柵を張っています。
- 空きが 364 MiB 未満なら何もしません。Windows の場合は先に「ディスクの管理」→ 対象のボリュームを右クリック →
  「ボリュームの縮小」で空きを作ってください（BitLocker が有効なら、Windows 側で回復キーを控え、必要に応じて一時停止してから）。

### ② ディスク全体（消去）

```
install clean ERASE
```

保護 MBR と新しい GPT（ESP 128 MiB〔4K セクタのディスクは 260 MiB〕・Chrox system・Chrox data）を作り、ディスクの中身をすべて
消します。`\EFI\BOOT\BOOTX64.EFI` に置くので、起動項目がなくてもそのディスクから起動できます。インストーラの画面では、赤いボタンを
6 秒以内に 2 回押したときだけ実行します。

### 対応している範囲

NVMe のディスクだけです（AHCI / SATA・USB ストレージは未対応）。デュアルブートは UEFI と GPT のディスクが前提です。ESP は FAT32 で
ある必要があります。

## しくみ

```
Limine 11.4.1 ──Multiboot2──▶ bsp/pc-x86_64-limine（C とアセンブリ: 起動・ページ表・ACPI・SMP・PCI・割り込み・フレームバッファ）
                                   │  extern "C"（整数・bool・Id だけが境界を越える）
                                   ▼
                            chrox/kernel/*.fsc（Fascon 1.0。名前順に 1 つのプログラムへ結合）
```

| ファイル | 役割 |
| --- | --- |
| `00_main` | 起動・コアの役割・トレイ・自己診断 |
| `10_gfx` | 描画・日本語の文字（CJK アトラス）・テキスト |
| `20_input` | キーボードとマウス（i8042）、Super キー |
| `30_wm` | ウィンドウ（最大化・左右の半分）・ダーティ矩形・メニュー |
| `33_keys` | 変えられるショートカット |
| `40_term` | ターミナルとシェル |
| `50_apps` | システムモニタ・テキストエディタ・ファイル |
| `52_custom` | 外観の好み・アプリの登録簿（削除と復元） |
| `55_settings` | 設定アプリ（5 ページ） |
| `57_security` | 管理者の許可・PIN（SHA-256）・監査ログ |
| `58_store` | 設定の保存（Chrox data パーティション） |
| `60_ime` | ローマ字かな・SKK 辞書 |
| `70_net` | e1000(e)・IPv4・TCP・ファイアウォール（コア 2） |
| `75_browser` | タブ・HTTP・HTML を文字に |
| `80_audio` | HD Audio・ビットパーフェクト・3D（コア 1） |
| `85_hpc` | 並列計算（コア 3 以降） |
| `90_storage` | NVMe・GPT・FAT32・インストーラ |
| `95_font8` | 8x8 の英数字フォント（起動時と予備の表示） |

- `tools/build_iso.py` が Fascon → C → clang → ld.lld → xorriso の順に ISO を作ります。日本語フォントのアトラス・SKK 辞書・
  カーネル自身・Limine の UEFI プログラム・ライセンス文は起動モジュールとして渡し、カーネルはコピーせずにその場で読みます
  （インストーラはここからディスクへ書き写します）。
- コアの間はチャネル（`chan`）と `critical` で守った共有領域（`shared arena`）だけでつながります。
- 詳しい設計と検証の記録は [docs/CHROX-1.0.ja.md](docs/CHROX-1.0.ja.md) にあります。

## ビルド

必要なもの: Python 3、clang と ld.lld（x86_64 の ELF を作れるもの）、xorriso、Fascon 1.0 のコンパイラ。コンパイラは Fascon の
VS Code 拡張（`fascon-1.0.0.vsix`）に入っている `fascon` を使います（[Fascon のリポジトリ](https://github.com/super-clutch/Fascon-programming-language)
の Releases から入手できます）。拡張を VS Code に入れてあれば `tools/build_iso.py` が自動で見つけます（WSL2 からは Windows 側に
入れた拡張の Linux 版も見つけます）。見つからないときは `--fascon <パス>` か環境変数 `FASCON` で指定してください。Limine 11.4.1 の
公式バイナリは `tools/chrox/limine-pins.json` の SHA-256 で検査されます。

```sh
python3 tools/build_iso.py --profile oss-public   # 公開用: 自由に再配布できるものだけ → build/chrox-oss.iso
python3 tools/build_iso.py --profile personal     # 自分用: 同じ中身 + 自分で置いた追加の資産
```

- 日本語フォントは Debian / Ubuntu の fonts-noto-cjk パッケージ（SHA-256 固定）から `tools/chrox/mkfont_cjk.py` で作ります。
  手元に `NotoSansCJK-Regular.ttc` があればそれを使います（`--offline`）。
- **Windows で**: WSL2（Ubuntu）の中で上のコマンドを使うのがいちばん確実です（`sudo apt install python3 clang lld xorriso`）。
  Windows に入れた VS Code 拡張の `bin/linux-x64/fascon` を WSL2 から使えます。
- **BIOS の PC で USB メモリから起動する場合**: Limine の `limine bios-install build/chrox-oss.iso` を一度実行してください（Limine の
  公式リリースに入っているホスト用の道具です）。UEFI の PC と、CD / ISO としての BIOS 起動には不要です。

## 試験

```sh
python3 tools/build_iso.py --out build/chrox-test.iso --cmdline "chrox.qemu_exit=1 chrox.selftest=1" --timeout 0
python3 tools/chrox/qemu_run.py --iso build/chrox-test.iso --step wait:CHROX-SELFTEST   # 19 項目の自己診断
tools/chrox/make_test_disk.sh win.img 4096                      # Windows 風の試験ディスク
python3 tools/chrox/check_install.py dual before.img win.img build/chrox-oss-public   # インストール後の検査
python3 tools/chrox/check_audio.py test out.wav 3 48000         # ビットパーフェクトの照合
```

Fascon コンパイラ自体の試験（`tests/run_tests.py`・`tools/compare_c.py`）は Fascon のリポジトリで行います。

## ライセンス

Chrox は Apache License 2.0（`LICENSE-APACHE`）、貢献は DCO（`DCO.md`）です。同梱する第三者の部品（Limine = BSD-2-Clause、
Noto Sans Mono CJK = SIL OFL 1.1、Fascon のランタイム = MIT OR Apache-2.0 など）は `THIRD_PARTY_NOTICES.md` を、暗号と輸出管理に
ついては `SECURITY.md` を見てください。GPL / LGPL のコードは含みません。

---

## English

Chrox is a PC operating system for x86_64 whose kernel and desktop are written in **Fascon 1.0**. It is built as a hybrid
ISO that boots on both UEFI and legacy BIOS, and each CPU core has a role. It has a desktop that shows and types Japanese,
networking, audio, and an installer to NVMe that can sit next to Windows.

> The version name is fixed at **Chrox 1.0**. Everything was checked in QEMU (q35, SeaBIOS / OVMF); nothing has been
> tried on real hardware yet.

### Highlights

- **An OS written in Fascon 1.0**: the kernel, the desktop, the apps and the drivers (network, audio, NVMe) are written in
  Fascon, a Rust-like language with no lifetime annotations. Memory safety is checked at compile time; there is no
  `unsafe` and no raw pointer. Data lives in fixed arenas addressed by generation-tagged Ids, so an Id to something already
  freed cannot be used, and integer overflow is detected. Only the small hardware layer (the BSP) is C and assembly.
- **One role per core**: core 0 desktop, input, Japanese input, storage and installer; core 1 audio; core 2 networking;
  cores 3 and up parallel computing. Cores meet only through channels and protected shared arenas, and the compiler's
  multi-core checks stop unprotected access.
- **Japanese**: Noto Sans Mono CJK text and kana-kanji input with an SKK-format dictionary; the desktop language switches
  between English and Japanese.
- **Secure defaults**: the firewall is on by default (unsolicited inbound traffic is dropped), there is no JavaScript
  engine, and HTTPS without TLS is refused. Changes that weaken security need administrator permission.
- **A non-destructive installer**: it writes only into unallocated space on a disk with Windows or Linux and never touches
  existing partitions or existing ESP files; a write fence in the driver keeps every write inside the allowed range.

### New in this version

Added in December 2026 (the version name stays 1.0):

| Feature | What it does |
| --- | --- |
| Shortcut settings | 16 actions whose keys you change in Settings (press Change, then the keys) or with the `keys` command. Keys the apps or the IME use, keys without a modifier and keys another action has are refused. The Super key is supported (a lone tap opens the start menu) |
| Window maximize | Maximize and restore from the title-bar button, a double click or Super+Up; Super+Left / Right and dragging to a screen edge snap to a half. Dragging a maximized window restores it; the terminal re-wraps its text to the current width |
| App removal | The text editor and the installer can be removed and restored (administrator permission); the browser and the system apps cannot |
| System customization | UI language, accent colour (6), wallpaper (6), icons, 12 / 24-hour clock, pointer speed and double-click interval, built on protected permissions: weakening changes need administrator permission (a PIN or a confirmation code). Settings are kept on the installed disk |

The self-test grew from 12 to 19 items: 19 / 19 in QEMU.

### Status

- ✅ Boot (UEFI and BIOS from CD / ISO), CPU features, PAT write-combining framebuffer, NX / SMEP / SMAP / PCID, SMP up to
  64 cores through the ACPI MADT (INIT-SIPI-SIPI, x2APIC), MSI / MSI-X, `chrox.cores=N`, `chrox.safe=1`.
- ✅ Desktop with windows (maximize, snap, restore), taskbar, start menu and tray clock; Japanese text and kana-kanji input.
- ✅ Customization, app removal and permission protection as described above; settings kept on the Chrox data partition.
- ✅ Networking: Intel e1000 / e1000e, ARP, IPv4, ICMP, UDP, DHCP, DNS, TCP (HTTP/1.1 client), a stateful firewall at the NIC.
- ✅ Audio: Intel HD Audio; bit-perfect output (a WAV capture matched 144,000 frames exactly) and 3D output (Brown-Duda
  structural HRTF in f64 with TPDF dither; ±12 dB and ±0.65 ms between the ears measured).
- ✅ Storage: NVMe, GPT (primary and backup checked by CRC32), FAT32 read and write with long names.
- ✅ Installer: (1) non-destructive dual boot, (2) whole disk (erase); a UEFI boot entry "Chrox 1.0". Both were checked
  byte for byte on disk images and booted from the disk afterwards.
- ⚠️ Browser: tabs, http:// pages as text with headings, lists and links, [JS: OFF] per tab; no CSS or images.
- ❌ Not implemented: TLS 1.3 / PQC (`https://` is refused), a JavaScript engine (QuickJS is not bundled), video, GPU
  drivers (the firmware framebuffer is used), Wi-Fi and Bluetooth, USB (xHCI), AHCI / SATA, IOMMU, Wine, the Windows
  installer `.exe`.

On real hardware: keyboard and mouse are PS/2 (i8042) only; USB keyboards work only when the firmware emulates PS/2. The
only network cards are e1000 / e1000e and the only disks NVMe.

### Try it

1. Get `chrox-oss.iso` and `chrox-oss.iso.sha256` from the Releases if they are published there, or build the ISO (below).
2. Check it: `sha256sum -c chrox-oss.iso.sha256` (Linux / WSL) or `Get-FileHash .\chrox-oss.iso -Algorithm SHA256`
   (PowerShell; compare with the value in the `.sha256` file, ignoring letter case).
3. Run it in QEMU:

   ```sh
   qemu-system-x86_64 -M q35 -cpu max -m 2G -smp 4 -cdrom chrox-oss.iso \
     -nic user,model=e1000 -device intel-hda -device hda-output
   ```

   Add OVMF for UEFI, or an NVMe disk (`-drive file=disk.img,if=none,id=d0 -device nvme,serial=1,drive=d0`) to try the
   installer.
4. For a real PC, write the ISO to a USB stick with Rufus (DD mode), balenaEtcher or `dd`.

### Keys and commands

| Task | Keys / commands |
| --- | --- |
| Open apps | desktop icons, the start menu (Super), Ctrl+Alt+T / M / E / F / B / S / N (Terminal, Monitor, Editor, Files, Browser, Settings, Network) |
| Windows | title-bar button or double click (maximize / restore), Super+Up / Down / Left / Right, Super+D, Alt+Tab, Alt+F4, drag to a screen edge, `win max` |
| Japanese input | Hankaku/Zenkaku; on a US layout Alt+` or Ctrl+Space (`kbd us` / `kbd jis` change the layout) |
| Shortcuts | Settings > Shortcuts (Change, then press the keys), `keys`, `keys set maximize super+up`, `keys reset all` |
| Appearance | Settings > Appearance, `theme lang ja`, `theme accent teal`, `theme wallpaper ocean`, `theme clock 12` |
| Apps | Settings > Apps, `apps`, `apps remove editor`, `apps restore editor` |
| Administrator | Settings > Security, `admin`, `admin unlock`, `admin pin`, `admin lock` (Super+L), `admin log`, `config save` |
| Network | `net`, `dhcp`, `ping 10.0.2.2 3`, `dns example.com`, `http example.com /`, `fw`, `fw allow 8080` |
| Audio | `audio`, `audio tone 440 2`, `audio test 3`, `audio 3d 8`, `audio mode bitperfect` / `audio mode 3d` |
| Disk | `disk`, `install`, `install dualboot yes`, `install clean ERASE` |
| Other | `help`, `cpu`, `pci`, `hpc bench`, `selftest`, `shutdown` |

### Customization and protected settings

Settings (Ctrl+Alt+S) has five pages: General, Appearance, Shortcuts, Apps and Security. Anyone may change the
appearance, the pointer, the keyboard layout and the shortcuts, and anything that strengthens security (firewall on,
closing a port, ignoring ping). Administrator permission is needed to turn the firewall off, allow an inbound port,
answer ping, remove or restore apps, change the PIN or the auto-lock, reset the settings, and to run the installer once a
PIN is set. Permission comes only from a prompt the kernel draws on top of everything, which only the keyboard and mouse
can answer: the PIN (stored only as a salted SHA-256 digest of 4096 rounds, compared in constant time; 5 wrong answers
start a lock-out from 30 s up to 15 min that survives a restart) or, without a PIN, a 4-digit code shown on the screen.
Administrator mode ends after the auto-lock time (Super+L ends it at once), and every grant, denial and protected change
is logged. Never changed by customization: NX / SMEP / SMAP, dropping malformed frames, the installer write fence, no
JavaScript engine, no HTTPS without TLS. Settings are written as CRC32-checked A / B records inside the reserved first MiB
of the Chrox data partition, fenced to that 4 KiB; a live session keeps them in RAM only. Firewall exceptions and
administrator mode are never stored: every boot starts with the secure defaults. Apps are built into the kernel, so
removing one hides it from the desktop, the menu, `open` and the shortcuts and stops it from starting; it can be restored
at any time.

### Install

`install` shows the plan. `install dualboot yes` installs next to Windows / Linux without touching them (make room first
with Windows Disk Management, "Shrink Volume"; with BitLocker, keep the recovery key first). `install clean ERASE` uses
the whole disk. The Installer app offers the same two modes (the erase button has to be pressed twice within 6 seconds).
NVMe disks only; dual boot needs UEFI, GPT and a FAT32 ESP.

### How it works

Limine boots the C / assembly BSP (`bsp/pc-x86_64-limine`: page tables, ACPI, SMP, PCI, interrupts, framebuffer) through
Multiboot2; only integers, booleans and Ids cross into the Fascon kernel (`chrox/kernel/*.fsc`, joined in name order into
one program; see the file table in the Japanese section). `tools/build_iso.py` runs Fascon → C → clang → ld.lld → xorriso;
the font atlas, the SKK dictionary, the kernel itself, the Limine UEFI program and the license texts are passed as boot
modules that the kernel reads in place. The design and verification record is in
[docs/CHROX-1.0.ja.md](docs/CHROX-1.0.ja.md) (English summary at the end).

### Build

Needs Python 3, clang and ld.lld, xorriso and the Fascon 1.0 compiler: the `fascon` inside the Fascon VS Code extension
(`fascon-1.0.0.vsix`, from the releases of the [Fascon repository](https://github.com/super-clutch/Fascon-programming-language)).
`tools/build_iso.py` finds it when the extension is installed (from WSL2 it also finds the Linux binary of an extension
installed on Windows); otherwise pass `--fascon <path>` or set `FASCON`. On Windows use WSL2 (Ubuntu).

```sh
python3 tools/build_iso.py --profile oss-public   # build/chrox-oss.iso (only freely redistributable parts)
python3 tools/build_iso.py --profile personal     # build/chrox-personal.iso (personal use)
python3 tools/build_iso.py --out build/chrox-test.iso --cmdline "chrox.qemu_exit=1 chrox.selftest=1" --timeout 0
python3 tools/chrox/qemu_run.py --iso build/chrox-test.iso --step wait:CHROX-SELFTEST   # the 19-item self-test
```

To boot a USB stick on a legacy-BIOS PC, run Limine's own `limine bios-install` on the ISO once (not needed for UEFI).

### License

Apache License 2.0 (`LICENSE-APACHE`) with DCO sign-off (`DCO.md`). Third-party parts (Limine BSD-2-Clause, Noto Sans Mono
CJK SIL OFL 1.1, the Fascon runtime MIT OR Apache-2.0, ...) are listed in `THIRD_PARTY_NOTICES.md`; cryptography and export
control in `SECURITY.md`. No GPL / LGPL code is included.
