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
| Linux (musl 動的) | arm64, amd64, armv7, mips, mipsle（`linux-<arch>-musldyn`） |
| Windows | amd64, arm64 |

### musl 動的リンク版（OpenWrt 向け）

`bin/linux-<arch>-musldyn/` は musl libc を共有リンクする版。
Zig は musl で動的リンクを作れないため（static-pie に固定される）、
musl.cc クロスツールチェーン（GCC 11、ビルドイメージの `/opt/muslcc`）で
ビルドする。C++ ランタイム（libstdc++）と 32 ビット版の libatomic は
静的にリンクされるので、実行時に必要なのは `/lib/ld-musl-<arch>.so.1`
だけ（全 musl システム標準）。mips（r1）版は r2/r6 搭載機でも動作する。

```bash
make linux-mipsle-musldyn   # 単体ビルド（ビルドイメージ内）
```

