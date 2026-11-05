# GPU PC リレーサーバー（C++ 実装）

GPU 搭載 PC の API サーバーへのリクエストを中継・制御するリレーサーバー。
Wake-on-LAN と SSH による自動起床、スリープ制御、API キー認証を備える。
Python 実装（`python/gpu_pc_relay_server.py`）の移植で、仕様・CLI は同一。
動作確認用スクリプトは `test/relay_smoke_test.py`（モック GPU API 内蔵、実機不要）。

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

## 動作確認（実機不要・モック GPU API 使用）

```bash
# Linux/arm64 バイナリ: Podman コンテナ内でスモークテスト
#   （テストスクリプトを ../test に配置したワークスペースで実行）
podman-compose -f compose.yaml run --rm smoke-linux-arm64

# macOS/arm64 バイナリ: コンテナを使わずローカルで
#   （test/relay_smoke_test.py を参照）
```

テストはテストスクリプト内蔵のモック GPU API に対して行うため、
実際の GPU PC への接続は不要。
