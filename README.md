# GPU PC リレーサーバー（C++ 実装）

GPU 搭載 PC の API サーバーへのリクエストを中継・制御するリレーサーバー。
Wake-on-LAN と SSH による自動起床、スリープ制御、API キー認証を備える。

## ビルド（Podman コンテナ内クロスビルド）

速度よりサイズ優先（`-Os`、セクション単位 GC、static、strip。
Zig 0.13 ツールチェーン）。`podman-compose` でビルドすると
`bin/{arch}/` にバイナリが出力される。

```bash
podman-compose -f compose.yaml build          # ビルドイメージ作成
podman-compose -f compose.yaml run --rm build # 全クロスターゲット
make macos-arm64                              # macOS/arm64 のみネイティブ
```

対応アーキテクチャ:

| 場所 | アーキテクチャ |
|---|---|
| macOS | arm64（`make` でネイティブビルド） |
| Linux | arm64, amd64, armv7 (musleabihf), mips, mipsle（全て静的リンク） |
| Windows | amd64, arm64 |

### OpenWrt SDK ビルド（任意）

Zig ビルドに加えて、公式 OpenWrt SDK を使った OpenWrt 用バイナリも生成できる。
`.env` の `OPENWRT_ARCHES` と `OPENWRT_VERSION` はデフォルトでコメントアウト
されており、両方を指定したときだけ有効になる。

```bash
# .env で OPENWRT_ARCHES / OPENWRT_VERSION を有効化してから
podman-compose run --rm openwrt   # bin/openwrt-<arch>/ に出力
```

- 対応アーキテクチャ: `arm64`, `amd64`, `armv7`, `mips`, `mipsle`
  （`OPENWRT_ARCHES` にカンマ区切りで列挙）
- リンクは全ターゲット共有リンク（OpenWrt 公式の C++ パッケージと同じ）。
  OpenWrt のツールチェーンは C++ の unwind support を共有 libgcc_s にしか
  含まず（libgcc_eh.a を同梱しない）静的リンクは構造的に不可能なため。
  端末側の実行時依存は `opkg install libstdcpp libgcc1`（musl libc と
  ld-musl は標準搭載）。musl 向け動的リンクなのでバイナリは 60KB 前後
- OpenWrt SDK は x86_64 ホスト専用の musl 環境ツールチェーンのため、専用イメージ
  （Alpine + `linux/amd64`、Apple Silicon では qemu TCG でエミュレーション）で
  ビルドする。ビルドに数分かかる
- SDK ターゲットはバージョンで名前が変わる: 24.10 以降は arm64 が `armsr/armv8`、
  armv7 が `armsr/armv7`。mips/mipsle は 24.10 で対象外になったため
  `OPENWRT_VERSION=23.05.x` を使う
- SDK ターゲット名・ファイル名の検出は sha256sums インデックスから行う
  （gcc バージョンがファイル名に埋め込まれているため）。ダウンロードした SDK は
  `openwrt-cache` ボリュームにキャッシュされる

