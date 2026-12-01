## CrossPoint Yomuka v0.8.6

> CrossPoint YomukaはCrossPoint Reader / CrossPoint JPを基にした非公式コミュニティフォークです。

### X4 Classic（X4 V2）対応

X4 Classic用のESP32-S3ファームウェアを追加しました。X3・旧X4の共通ESP32-C3ファームウェアとは別ファイルです。純正Classicからの初回導入と導入後のSDカード更新には`firmware-x4-classic.bin`を使用します。初回導入は[Classic専用手順](https://github.com/ponto1216-ai/crosspoint-jp/blob/main/docs/firmware-update-ja.md#x4-classicの初回導入pc)に従い、上流Web FlasherのCustom .binを選んでください。旧X4用の`firmware.bin`はClassicには使えません。

Classicでは、表示・6操作キー・読書・SDフォント・挿絵・しおり・読書位置復元・青空文庫・WebUI・Calibre・読書データ移行を実機で確認しました。USBを外したスリープ復帰、RTC ON/OFF各10回、Wi-Fi時刻同期後の時計保持、約7時間48分のスリープ後の時刻一致も確認しました。

サイドボタンのヒントをX3と同じ左右配置へ調整しました。4方向の読書操作とメニュー操作、ルビ位置調整、行間設定のボタン対応を実機で確認しました。受信した読書データの取り込み時クラッシュ、一括キャッシュ生成後のカーソル連続移動、Wi-Fi同期後にRTCが古い時刻のまま残る問題を修正しました。

確認済みの実機はUC8279・VER `0x68`の1個体です。別の表示コントローラ個体、USBストレージ、充電状態の自動判定、傾きページ送り、スリープ電流、Recoveryからの実書込は未確認または非対応です。詳細は[X4 Classicの案内](https://github.com/ponto1216-ai/crosspoint-jp/blob/main/docs/x4-classic-ja.md)を参照してください。

### X3・旧X4

共通ファームウェアは`firmware.bin`です。v0.8.6候補で両機種の起動、EPUB/TXT・SDフォント・挿絵・章跨ぎ、4方向のボタン、スリープ復帰、Wi-Fi/WebUI、Classic用binの拒否を実機確認しました。X3でPNG挿絵が一度空白になりましたが、スリープ復帰後に同じページが表示され、キャッシュ削除・再生成でも再現していません。原因未確定の一時事象として記録し、再発時に診断ログを取得します。

### 配布ファイル

| 端末 | SDカード更新 | 初回書き込み・復旧用 |
|---|---|---|
| X3・旧X4（ESP32-C3） | `firmware.bin` | `bootloader.bin`、`partitions.bin` |
| X4 Classic（ESP32-S3） | `firmware-x4-classic.bin` | 同じbinを上流Web FlasherのCustom .binで使用。Classic用bootloader/partitionsは配布しない |

`SHA256SUMS.txt`で各ファイルのハッシュを確認できます。更新前にSDカードの本・フォント・設定をバックアップしてください。ClassicのWeb初回導入はUC8279/VER `0x68`の1個体で確認済みです。別のパネル個体と全フラッシュからの純正復元は未検証です。

Classicでは導入前に、その端末自身の全フラッシュを保存してください。上流Web FlasherのClassic向け純正英語版へ切り替える試験は、この個体で「LittleFS 起動失敗」となりました。純正へ戻す方法としては案内していません。

BluetoothページターナーとIssue #44の復帰速度改善は別作業です。
