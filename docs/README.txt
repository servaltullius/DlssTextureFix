DLSS Freeze Fix (DlssTextureFix) 1.0.0

Stops one cause of GPU freezes with DLSS in DirectX 11 on NVIDIA cards: DLSS reads the
wrong texture, and the GPU stops when the game deletes it, usually while loading a save.

Needs:    SKSE64 for your game version (https://skse.silverlock.org/). Nothing else.
Install:  with MO2 or Vortex.
Remove:   at any time. Nothing is stored in your save.

Check:    play for a minute, then open
          Documents\My Games\Skyrim Special Edition\SKSE\DlssTextureFix.log
          (GOG: "Skyrim Special Edition GOG", VR: "Skyrim VR")

          "corrected from here on"      the problem was there and is being fixed
          "textures: checked"           the plugin compares the numbers of the textures;
                                        without the line above, all were right so far
          "textures: not checked yet"   too early to tell, look again later
          "nothing will be changed"     no help with this driver or DLSS version
          "no NVIDIA driver here"       you do not need this mod

After a driver update, look at the log again.

------------------------------------------------------------------------------

NVIDIA 그래픽카드에서 DirectX 11 DLSS를 쓸 때 GPU가 멈추는 원인 한 가지를 고칩니다.
DLSS가 엉뚱한 텍스처를 읽다가, 게임이 그 텍스처를 지우는 순간 GPU가 멈추는 문제입니다.
주로 세이브를 불러올 때 일어납니다.

필요한 것  게임 버전에 맞는 SKSE64 (https://skse.silverlock.org/)
설치       MO2나 Vortex로 설치합니다.
제거       언제든 뺄 수 있습니다. 세이브에 아무것도 남기지 않습니다.

확인       1분쯤 플레이한 뒤 아래 파일을 엽니다.
           문서\My Games\Skyrim Special Edition\SKSE\DlssTextureFix.log
           (GOG판은 "Skyrim Special Edition GOG", VR은 "Skyrim VR")

           "corrected from here on"      문제가 있었고 고치는 중
           "textures: checked"           텍스처 번호를 비교하는 중.
                                         위 문구가 없으면 지금까지 모두 맞았음
           "textures: not checked yet"   아직 알 수 없음. 나중에 다시 확인
           "nothing will be changed"     이 드라이버나 DLSS 버전에서는 도움이 안 됨
           "no NVIDIA driver here"       이 모드가 필요 없음

그래픽 드라이버를 업데이트했다면 로그를 다시 확인하세요.
