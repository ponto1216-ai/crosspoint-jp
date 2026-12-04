## CrossPoint Yomuka v0.8.7

> CrossPoint YomukaはCrossPoint Reader / CrossPoint JPを基にした非公式コミュニティフォークです。

### 変更点

- [Issue #46](https://github.com/ponto1216-ai/crosspoint-jp/issues/46): `/.crosspoint/books` がないSDカードで読書データ共有の項目を開くとクラッシュする問題を修正しました。読書履歴だけにある本も共有候補として表示します。
- [Issue #44](https://github.com/ponto1216-ai/crosspoint-jp/issues/44): リセット後の起動とスリープからの復帰を、画面で見分けやすくしました。X3・旧X4・X4 Classicでは、スリープ復帰時は起動画面を省いてホーム画面や読書画面へ直接戻ります。物理リセット、ファームウェア更新後の再起動、電池を入れ直した後の起動では起動画面を表示します。
- X4 Classicの読書メーターをX3と同じ概要・詳細の2ページ表示に揃えました。集計値の計算と保存は従来から機種共通です。時刻が未設定の場合もX3と同様に時刻同期へ進めます。

### 配布ファイル

| 端末 | SDカード更新 | 初回書き込み・復旧用 |
|---|---|---|
| X3・旧X4（ESP32-C3） | `firmware.bin` | `bootloader.bin`、`partitions.bin` |
| X4 Classic（ESP32-S3） | `firmware-x4-classic.bin` | 同じbinを上流Web FlasherのCustom .binで使用。Classic用bootloader/partitionsは配布しない |

Bluetoothページターナーはこの版には含みません。
