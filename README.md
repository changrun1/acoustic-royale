# 聲音皇室戰爭

兩支 Android 手機不用網路、不用藍牙，只靠喇叭和麥克風就能即時對戰皇室戰爭 1.9.2。每支手機上各跑一個小伺服器，出牌、表情和時鐘同步都變成 8–16 kHz 的聲音傳給對方。

個人興趣專案，與 Supercell 無關，也未經其認可。

## 怎麼玩

需要兩支 **Android 10 以上**的 64 位元手機，各留約 500 MB 空間。開飛航模式也能玩。

1. 兩支手機都從 [Releases](https://github.com/changrun1/acoustic-royale/releases) 下載 `AcousticRoyale.apk` 並安裝。Android 會警告來源不明，需要手動允許。
2. 下載[遊戲檔](#遊戲檔)，但**不用安裝它**。
3. 打開「聲音皇室戰爭」，允許麥克風，按「選擇遊戲檔」選剛才下載的檔案。只需要做一次。
4. 一個人選 **P1**，另一個人選 **P2**，按「開始」進入遊戲。
5. 拔掉耳機、中斷藍牙音訊，媒體音量調到 30–50%，兩支手機放在一公尺內。
6. 兩邊都按「對戰」，幾秒內就會配對。

同一個房間一次只能有一組人玩，因為大家用的是同一段頻率。

## 遊戲檔

App 裡不含遊戲本身。請到 AstralRoyale 專案的[客戶端下載頁](https://github.com/Greedycell/AstralRoyaleLegacy/releases/tag/Clients)下載 **`astralroyale_1.9.2.apk`**（103 MB）。只認得這一版，1.9.1、1.9.3 或官方版都不行。

App 匯入時會把連線位址改成手機自己，並從裡面讀取卡牌資料。改過的遊戲只存在這個 App 裡。

## 玩不起來

| 狀況 | 可以試試 |
|---|---|
| 一直配對不到 | 確認兩邊選的角色不同、都按了「對戰」。等不到回應時會自動慢慢加大聲，先等 15 秒，再把媒體音量調高一點 |
| 牌常常很慢才出現 | 靠近一點，喇叭和麥克風別被手擋住，或兩個人互換 P1、P2 |
| 狀態顯示「麥克風完全沒有聲音」 | 檢查系統的麥克風隱私開關，關掉正在錄音或通話的 App |
| 「測試喇叭和麥克風」失敗 | 關掉手機的 Dolby、等化器等音效增強 |
| 進遊戲後卡住 | 回到 App 按「重新啟動」 |

## 怎麼做到的

- **只傳操作。** 遊戲兩邊各自模擬同一場戰鬥，所以一張牌只要傳 6 個位元組：什麼時間、哪張牌、放哪裡。
- **同時收發。** P1 用 8.2–9.9 和 12.5–14.2 kHz，P2 用 10.4–12.0 和 14.7–16.4 kHz。各用兩段，一段被干擾時另一段還能撐住。
- **抗噪。** 約 140 個音同時發送（OFDM），加上糾錯碼。每張牌重複送 2–6 次，收方把聽不清楚的幾份疊起來解，對方確認後就不再重送。一份只要 139 毫秒。
- **延遲。** 保留原版按下後約一秒上場的手感，把多出來的時間用來重複傳送與抗噪，環境很吵時才自動再拉長。
- **適應不同手機。** 兩邊會互相回報聽得多清楚：聽得清楚就小聲一點，聽不清楚就加大聲並多送幾份。自己的喇叭如果大到讓自己的麥克風爆音，也會自動降下來。

## 測試狀況

- 兩台 Android 真機互打（Samsung 手機配平板）：已實測打通（含自動音量、防爆音與開局時鐘同步修正）。
- 手機對電腦：Samsung 手機（Android 16）對電腦打過，沒有牌遲到，兩邊戰場的檢查碼一致。
- 遊戲檔匯入流程：目前只在 Android 16 模擬器上測過，還沒在真手機上測過。
- 其他廠牌和機型的裝置：還沒試過。遇到問題歡迎開 issue，附上手機型號和「狀態」欄的內容。

## 電腦對手機

電腦這邊需要 Windows、Python 3.11+（`numpy`、`sounddevice`）、.NET 8/9 SDK、MinGW 的 `g++`，以及一個 Android 模擬器（以 LDPlayer 9 測試）。

```
python sources.py
cd ref_astral/ClashRoyale && dotnet build -c Release -f net8.0 && cd ../..
cd modem && g++ -std=c++17 -O3 -march=x86-64-v3 -ffast-math -shared -static -o acoustic_core.dll capi.cpp && cd ..
python patch_apk.py          # 遊戲檔先放在 apk/，產生的 apk/cr_pc_9339.apk 裝進模擬器
python start_pc_demo.py      # 電腦是 P1，手機選 P2
```

打完後 `python check_match.py` 會比對電腦和手機的紀錄，看有沒有牌遲到、兩邊戰場是否一致。手機用 USB 接 adb。

## 從原始碼建置 App

需要 Android Studio（SDK 35、NDK）和 .NET 9 SDK。32 位元轉譯層的其他部分沿用已發布的 APK，所以先把它放到 `apk/AcousticRoyale.apk`：

```
python sources.py
python build_phone.py        # --install 會順便用 adb 安裝
```

沒有自己的簽章金鑰時會用這台電腦的 debug 金鑰，要先移除手機上的舊版才裝得上。

不需要手機、也不會發出聲音的測試：

```
python modem/test_core.py
python test_e2e_sound_match.py --noise-db 12           # 電腦對手機，吵雜的房間
python test_e2e_sound_match.py --phones                # 手機對手機
```

| 檔案 | 內容 |
|---|---|
| `modem/acoustic_core.hpp` | 聲音數據機本體，手機和電腦共用 |
| `modem/android_engine.cpp` | 手機的音訊輸入輸出 |
| `patches/server/files/…/AcousticBridge.cs` | 對戰協定：配對、出牌、確認、時鐘同步、自動音量 |
| `patches/android/files/…` | App 畫面、遊戲檔匯入、背景服務 |
| `acoustic_bridge.py` | 電腦的音訊輸入輸出，以及無聲的模擬房間 |

## 授權

- 本專案自己的程式（`patches/` 以外）：[MIT](LICENSE)。
- `patches/server` 與 App 內的伺服器源自 [AstralRoyaleLegacy](https://github.com/Greedycell/AstralRoyaleLegacy)，採 GPL-3.0。
- `patches/android` 與 App 本身源自 [ZettaBridge](https://github.com/ZailoxTT/ZettaBridge)，採 PolyForm Noncommercial 1.0.0 加 PolyForm Perimeter 1.0.1。**因此 APK 只能非商業使用。**
- APK 另含 [.NET](https://github.com/dotnet/runtime)（MIT）、[dynarmic](https://github.com/Vita3K/dynarmic)（0BSD）、[HiddenApiBypass](https://github.com/LSPosed/AndroidHiddenApiBypass) 與 Android 開放原始碼計畫的系統函式庫（Apache-2.0、BSD）。
