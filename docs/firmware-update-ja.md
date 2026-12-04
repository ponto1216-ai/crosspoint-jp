# ファームウェアの導入と更新

[マニュアルの目次](manual-ja.md)

## 方法を選ぶ

| 現在の状態 | 方法 |
|---|---|
| X3・旧X4へYomukaを初めて入れる | PCのWeb Flasherから導入 |
| X4 Classicへ初めて入れる | [Classic専用のWeb導入手順](#x4-classicの初回導入pc)を確認 |
| Yomukaが動作しSD更新メニューを開ける | SDカードから更新 |
| 起動不能・SD更新を開けない | 発生画面を記録し、配布版の説明と下の復旧案内を確認 |
| 純正ファームウェアに戻す | [機種別の復元案内](#純正ファームウェアに戻す)を確認 |

X3と旧X4は共通のESP32-C3用ファームウェア、X4 Classicは専用のESP32-S3用ファームウェアです。[Releases](https://github.com/ponto1216-ai/crosspoint-jp/releases)で導入する版と既知の制限を確認し、十分に充電し、SDカードの書籍・設定・フォントをバックアップしてください。

> [!CAUTION]
> X4 Classic（X4 V2）へX3・旧X4用の`firmware.bin`を書き込まないでください。Classicには`firmware-x4-classic.bin`を使用します。詳細は[X4 Classicの案内](x4-classic-ja.md)を参照してください。

## 初回導入（PC）

以下のYomuka Web Flasher手順はX3・旧X4向けです。X4 Classicは次の専用手順を参照してください。

1. [Yomuka Web Flasher](https://ponto1216-ai.github.io/crosspoint-jp/) をPCのChromeまたはEdgeで開きます。
2. 端末を **X3 / 旧X4** に設定し、**安定版 (Stable)** を明示的に選んで表示された版を確認します。開発版と取り違えないでください。
3. データ通信できるUSB-Cケーブルで端末をPCにつなぎます。
4. **インストール** を押し、端末のシリアルポートを選びます。画面の案内と消去の確認を読んで進めます。
5. 完了までケーブルを抜かずに待ちます。起動後は[はじめて使う](getting-started-ja.md)へ進みます。

初回書き込みでは端末内の既存ファームウェアやデータが消去されます。端末が候補に出ない場合はケーブルとUSBポートを確認し、解決しない場合は端末・表示内容を添えて報告してください。

## X4 Classicの初回導入（PC）

この経路は、純正状態のX4 Classic（UC8279、VER `0x68`の1個体）からv0.8.6候補を導入し、画面・読書・USBなしのスリープ復帰まで実機確認しました。上流CrossPointのWeb Flasherを使用します。Yomuka Web FlasherではClassicのインストール操作を無効にしています。

1. 導入前に、[上流のAdvanced flash controls](https://crosspointreader.com/debug)で **Back up full flash → Save full flash** を実行し、その端末自身の16 MBバックアップを安全な場所に保管します。保存された`flash.bin`が16,777,216バイトあることを確認してください。SDカードの本・フォント・設定も別にバックアップします。全フラッシュには端末固有の情報が含まれるため、公開しないでください。この画面からのバックアップ取得と全フラッシュの書き戻しは、Yomukaでは実機未検証です。
2. [Yomukaのリリース](https://github.com/ponto1216-ai/crosspoint-jp/releases)から **`firmware-x4-classic.bin`** をダウンロードします。X3・旧X4用`firmware.bin`や`bootloader.bin`、`partitions.bin`は選ばないでください。
3. [上流のインストールページ](https://crosspointreader.com/install)をPCのChromeまたはEdgeで開き、機種 **X4 Classic** を選びます。**Advanced options → Custom .bin** を開いて、ダウンロードした`firmware-x4-classic.bin`を指定します。
4. 画面に **Upload a .bin file to flash to the OTA partition** と表示され、機種とファイル名が正しいことを確認して **Flash** を押します。**Factory Firmware**、**Write full flash**、**Repair** はこの導入では選びません。
5. 完了後は画面の指示に従ってUSBを抜き差しし、電源ボタンで起動します。診断画面で書き込んだファームウェアのバージョンと`X4 Classic`を確認し、1冊開いてページ送りとスリープ復帰を試します。

この実機では導入前後のブートローダー・パーティション表・NVSが全バイト一致し、起動先情報だけがapp1へ切り替わりました。別のパネル個体、USB書き込みが制限された個体では未検証です。上流のUnlockerはYomukaの導入経路として使わないでください。

## SDカードから更新

この手順はYomukaを導入済みの端末向けです。Classicの純正ファームウェアからは、上のWeb初回導入手順を使います。

1. 使用するリリースから、X3・旧X4なら **`firmware.bin`**、X4 Classicなら **`firmware-x4-classic.bin`** をダウンロードします。
2. 名前を変えずにSDカードへコピーします。見つけやすいようカード直下に置けます。
3. PCから安全に取り外し、端末へ戻します。
4. **設定 → 管理 → SDカードファームウェア更新** を開き、コピーした機種別のbinを選びます。
5. ファイルの検査後、確認画面のファイル名を確かめて更新を実行します。
6. 完了すると自動で再起動します。書き込み中は電源を切ったりSDカードを抜いたりしないでください。

ファイル選択画面では、更新に使用する機種別のbinを選びます。フォルダや別のbinファイルと取り違えないでください。

<img src="images/firmware/firmware-file-select-x3.png" alt="X3のSDカードファームウェア更新でfirmware.binを選択している画面" width="360">

確認画面には、更新を行う端末と選択したファイル名が表示されます。両方を確認してから **確認** を選びます。

<img src="images/firmware/firmware-confirm-x3.png" alt="X3でfirmware.binによるファームウェア更新を確認する画面" width="360">

| 配布ファイル | 用途 |
|---|---|
| firmware.bin | X3・旧X4のSDカード更新 |
| firmware-x4-classic.bin | X4 ClassicのSDカード更新 |
| bootloader.bin / partitions.bin | X3・旧X4の初回書き込み・復旧用。通常のSD更新で選ばない |
| SHA256SUMS.txt | ダウンロードした配布物の照合用 |

## 更新後の確認

診断画面でバージョンを確認し、1冊開いてフォント、ページ送り、しおり、スリープ・復帰を確認します。レイアウトやキャッシュ形式が変わった版では、初回に読書キャッシュを再生成するため時間がかかる場合があります。

旧版からの移行に固有の注意は、導入する版のリリースノートを参照してください。キャッシュ形式やSDフォントの配布が変わる版では、再生成やフォント更新の要否もリリースノートに記載します。

## 更新が失敗する・起動しない

ファイル名、入手元、表示されたエラーを記録します。無効なファームウェア等のエラーなら、配布ファイルを再取得してコピーし直してください。正常に起動できる場合は[診断レポート](reporting-bugs-ja.md)を保存します。

復旧画面でSDのファイル選択が出る場合も、同じ機種・版のファームウェアbinを選びます。Web Flasherでの再書き込みは端末内データの消去を伴う場合があります。繰り返し失敗する場合は、[不具合の報告](reporting-bugs-ja.md)へ進んでください。

## 純正ファームウェアに戻す

**X3・旧X4:** [上流CrossPointのWeb Flasher](https://crosspointreader.com/install)で端末の機種を選び、その機種の純正ファームウェアを書き込みます。上流の[復元案内](https://github.com/crosspoint-reader/crosspoint-reader#revert-to-official-firmware)も参照してください。YomukaのWeb Flasherには純正ファームウェアの書き戻し機能はありません。X3と旧X4はYomukaでは共通binですが、純正へ戻すときは**それぞれの機種に合う純正ファームウェア**を選んでください。この経路でのYomukaからの復元は実機未検証です。

**X4 Classic:** 上流Web FlasherにはClassic向けの純正英語版が表示されますが、検証個体でその版へ切り替えた際は「LittleFS 起動失敗」と表示され、正常起動しませんでした。現時点ではこの経路を復元手順として案内しません。導入前に**その端末自身から保存した全フラッシュ**を保持してください。全フラッシュからの復元は端末内の状態を保存時点に戻す操作で、Yomukaから純正への実機書き戻しは未確認です。別個体のバックアップやX3・旧X4用ファイルを使わないでください。

いずれも書き戻す前に、SDカードの本・フォントとYomukaの設定・読書記録など、残したいデータをバックアップしてください。純正ファームウェアでYomukaの設定や読書記録をそのまま利用できるとは限りません。
