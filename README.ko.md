# Insta360StreamPlugin

Windows용 Unity에서 Insta360 카메라의 듀얼 어안 영상을 실시간으로 표시합니다. 예제 씬은 구체에 전방·후방 스트림 텍스처를 입힙니다.

## 영상 처리

네이티브 디코더가 H.264/H.265 영상을 디코딩해 용량이 제한된 스트림별 큐에 넣습니다. 매 프레임 끝에 Unity 렌더 스레드가 Direct3D 11 또는 12로 텍스처를 갱신합니다. C# 컴포넌트는 텍스처를 등록하고 디코딩 해상도가 바뀌면 해당 텍스처를 교체합니다.

Windows Direct3D 12에서 8비트 NV12 출력과 Enable Zero Copy를 사용하면 자동 모드는 D3D12VA를 우선합니다. D3D12VA 직접 복사에는 별도 디코딩 참조 텍스처가 필요합니다. CUDA 연동을 포함해 빌드하면 같은 GPU의 CUDA/NVDEC에서 디코딩한 NV12도 CPU 메모리를 거치지 않고 Unity 텍스처로 복사할 수 있습니다. 지원 조건을 충족하지 않으면 CPU 메모리를 거쳐 업로드합니다. GPU 복사에 복구할 수 없는 오류가 발생하면 해당 스트림은 다시 시작할 때까지 CPU 업로드로 전환합니다.

## 빌드 및 실행

1. Visual Studio 2022의 C++ 개발 도구를 설치하고 프로젝트의 Direct3D 12 NuGet 패키지를 복원합니다.
2. Insta360 Camera SDK 2.2.4는 `PluginSource/third_party/CameraSDK`에, FFmpeg 8.1 LGPL 공유 라이브러리는 `PluginSource/third_party/ffmpeg`에 넣습니다. 다른 위치를 쓰려면 `INSTA360_SDK_DIR`와 `FFMPEG_DIR`를 각 루트 디렉터리로 지정합니다. 빌드에 CUDA Toolkit과 NPP는 필요하지 않습니다.
3. 네이티브 Visual Studio 솔루션을 x64로 빌드합니다. CUDA–D3D12를 사용하려면 빌드 전에 `CUDA_INCLUDE_DIR`을 CUDA Driver API 헤더 `cuda.h`가 있는 디렉터리로 지정합니다. 실행 시에는 설치된 NVIDIA 드라이버의 `nvcuda.dll`을 불러옵니다. `PluginSource/scripts/deploy_plugins.ps1`로 플러그인과 런타임 DLL을 배치합니다. `PluginSource/CMakeLists.txt`의 네이티브 테스트도 같은 헤더 경로를 사용합니다. CUDA 검증을 필수로 하려면 테스트 실행 시 `INSTA360_TEST_REQUIRE_CUDA_D3D12=1`을 지정합니다.
4. UnityProject의 예제 씬을 엽니다. 구체의 렌더러와 컴포넌트의 Skybox Material에 듀얼 어안 머티리얼을 연결합니다. 인스펙터에서 디코더, 해상도, 비트레이트를 선택합니다. 녹화하려면 Enable Video Save를 켭니다. 경로를 비워 두면 Unity의 영구 데이터 디렉터리에 저장합니다.

## RTX 3080 검증 결과

RTX 3080(드라이버 621.01)과 FFmpeg 8.1 환경에서 `68ad2b1`의 Release x64 플러그인이 네이티브 테스트 7개를 모두 통과했습니다. H.264 1280×1280·1440×1440 및 HEVC 1920×1080에서 두 스트림을 CUDA/NVDEC로 디코딩했고, CPU 메모리를 거쳐 업로드한 NV12 픽셀이 GPU 리드백 결과와 일치했습니다. 이 조건에서는 D3D12VA 직접 복사에 필요한 별도 참조 텍스처 조건을 충족하지 않았습니다. Unity 6000.0.39f1도 RTX 3080에서 Direct3D 12를 초기화하고 배치 모드에서 스크립트 컴파일과 셰이더 임포트를 마쳤습니다.

CUDA 연동을 포함한 플러그인은 위 세 해상도에서 스트림마다 프레임을 세 번 제출해 Y·UV 픽셀 리드백을 통과했습니다. 한 스트림에 잘못된 텍스처 형식을 전달했을 때 해당 스트림은 CPU 업로드로 복구했고 다른 스트림은 CUDA 연동을 유지했습니다. 카메라 없이 진행한 테스트에는 Camera SDK 1.1.0을 사용했습니다. 장시간 처리량, Unity Play Mode 렌더링, 실물 카메라 스트리밍은 미검증입니다.

## 개발 계획

기본 출력 형식인 NV12는 원본 해상도의 R8 밝기 텍스처와 가로·세로가 절반인 RG16 UV 텍스처를 업로드합니다. 하드웨어 NV12와 소프트웨어 YUV420P 디코딩 경로에서는 `sws_scale`을 호출하지 않습니다. `FishEyeSkybox.shader`가 영상을 상하 반전하고 프레임에 지정된 BT.709, BT.601 또는 BT.2020 행렬과 제한 범위 또는 전체 범위를 적용해 RGB로 변환합니다. 기존 경로를 사용하려면 Output Format에서 RGBA를 선택하세요.

향후에는 렌즈 보정과 스티칭 메타데이터, 자이로 안정화, 실시간 오디오 재생을 검토할 수 있습니다.

## 라이선스

프로젝트 코드는 MIT 라이선스를 따릅니다. Unity 예제 코드는 Unity Companion License를, Insta360 SDK는 별도 이용 조건을 따릅니다. 지정한 FFmpeg 공유 빌드는 LGPL을 따릅니다. DLL 배포 시 라이선스 고지를 유지하고 해당 재배포 조건을 준수하세요.
