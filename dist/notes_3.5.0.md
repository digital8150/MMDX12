# MMDX12 3.5.0 — Studio Workflow, Library Sorting and Cleaner Many-Light Rendering

> 🌐 **Language:** [한국어](#한국어) · [English](#english) · [日本語](#日本語) · [简体中文](#简体中文)

## 한국어
### ✨ 새 기능
- **라이브러리 정렬**: 로비 라이브러리에서 이름순(숫자를 자연스럽게, "Orbit 2"가 "Orbit 10"보다 앞) 또는 최근 사용순으로 정렬할 수 있어요. 캐릭터·스테이지·곡 탭과 스튜디오의 라이브러리 추가 창이 같은 설정을 써요.
- **스튜디오: 로비에서 고른 셰이더와 MME가 그대로 따라와요**: 로비에서 캐릭터에 고른 셰이더 팩(파라미터, 재질별 설정 포함)과 MME 이펙트가 스튜디오로 가져갈 때도 유지돼요. 저장된 프로젝트는 원래 설정을 그대로 써요.
- **스튜디오: 볼륨 팝업 개선**: 불러온 오디오 파일 이름, 출력 레벨 미터, 음소거 버튼이 생겼어요. 볼륨 값을 직접 입력할 수도 있어요.
- **스튜디오: 카메라 거리 연동**: 카메라 키의 거리 칸 옆 연동 버튼을 켜면, 거리를 바꿀 때 카메라 위치는 그대로 두고 대상점이 시선 방향으로 움직여요.
- **스튜디오: 리본에서 설정 열기**: 스튜디오 리본에서도 설정 창을 열 수 있어요.
- **스튜디오: VMD 불러오기 전에 병합/교체 선택**: 이미 키가 있는 모델이나 카메라에 VMD를 불러오면 병합할지, 비우고 불러올지 물어봐요.

### 🐞 수정 및 개선
- **조명이 많은 스테이지의 패스 트레이싱·GI 렌더 노이즈가 크게 줄었어요**: 셰이딩 지점에서 실제로 영향을 주는 조명과 발광면을 골라 샘플링해서 반짝이는 점 노이즈가 훨씬 적어요.
- **조명이 많은 스테이지에서 조명이 사각형으로 빠지던 문제를 고쳤어요**: 조명이 16개를 넘는 스테이지에서 화면 일부가 다른 구역의 조명 목록을 읽던 버그예요(볼류메트릭 안개 포함).
- **래스터에서도 평평한 유리에 장면이 비쳐요**: 투과 재질의 평평한 유리가 장면을 반사해요.
- **RT 반사에 모든 조명이 비쳐요**: 반사된 표면이 처음 64개 조명만 받던 제한을 256개로 늘렸어요.
- **스테이지 제작: 발광 세기만 지정한 재질 규칙이 제대로 동작해요**: 발광이 꺼지던 문제를 고쳐서, 재질 고유의 발광에 세기를 곱해요.
- **아주 긴 텍스처를 쓰는 모델이 불러와져요**: 한 변이 16384 px를 넘는 이미지는 자동으로 줄여서 불러와요(예: 40000 × 30 텍스처를 쓰는 관람차).
- **모델을 불러오다 실패했을 때 장치 오류로 멈추던 문제를 고쳤어요**: 실패한 부분만 빠지고 나머지는 정상적으로 불러와요.
- **스튜디오 조명·소품 칸의 실행 취소가 정확해요**: 값을 드래그하거나 직접 입력한 것이 실행 취소 한 번으로 되돌아가요.

### 🙏 기여
- 라이브러리 정렬, 볼륨 팝업, 카메라 거리 연동, 셰이더/MME 유지, 리본 설정 버튼(이슈 #43)과 긴 텍스처·모델 업로드 수정은 quasiquiescent 님의 제안과 기여예요. 감사합니다!

### 📦 안내
- 자동 업데이트로 받을 수 있어요(변경된 파일만 내려받아요).
- 업데이트 직후 첫 실행은 셰이더를 다시 컴파일해서 평소보다 오래 걸려요.

## English
### ✨ What's New
- **Library sorting**: sort the lobby library by name (natural order, "Orbit 2" before "Orbit 10") or by recent use. The character, stage and song tabs and the Studio's library add popup share the setting.
- **Studio: your lobby shader and MME come along**: the shader pack (with its parameters and per-material settings) and the MME effect you picked for a character in the lobby stay with it when it enters the Studio. Saved projects keep their own.
- **Studio: better volume popover**: shows the loaded audio file, an output level meter and a mute button, and the volume can be typed in.
- **Studio: camera distance link**: with the link button next to a camera key's distance field on, changing the distance keeps the camera where it is and moves the target along the view direction.
- **Studio: settings from the ribbon**: the settings popup now opens from the Studio ribbon too.
- **Studio: merge or replace on VMD import**: importing a VMD onto a model or camera that already has keys asks whether to merge or clear and import.

### 🐞 Fixes and improvements
- **Much less noise in path-traced and GI renders of many-light stages**: light and emissive picks now favour what actually reaches the shading point, so the sparkle noise is far lower.
- **Lights no longer drop out in blocks on stages with many lights**: on stages with more than 16 lights, parts of the screen read another area's light list (volumetric fog included).
- **Flat glass reflects the scene in the raster renderer too**: flat transmissive glass now shows a reflection of the scene.
- **RT reflections see every light**: a reflected surface was lit by the first 64 lights only; the limit is now 256.
- **Stage authoring: strength-only emissive rules work**: a material rule with only an emissive strength turned the emission off; it now scales the material's own emission.
- **Models with very long textures load**: an image side over 16384 px is scaled down to fit (e.g. a Ferris wheel with a 40000 × 30 texture).
- **A failed model load no longer hangs the device**: only the failed part is left out and the rest loads.
- **Studio light and prop fields undo correctly**: a drag or a typed value is one undo step.

### 🙏 Thanks
- Library sorting, the volume popover, the camera distance link, carrying the shader / MME choice, the ribbon settings button (issue #43) and the long-texture and model-upload fixes were proposed and contributed by quasiquiescent. Thank you!

### 📦 Notes
- Available through the automatic updater (only changed files are downloaded).
- The first start after the update compiles the shaders again and takes longer than usual.

## 日本語
### ✨ 新機能
- **ライブラリの並べ替え**: ロビーのライブラリを名前順（数字を自然順で、"Orbit 2" が "Orbit 10" より前）または最近使った順に並べ替えられます。キャラクター・ステージ・曲のタブとスタジオのライブラリ追加画面で設定が共通です。
- **スタジオ: ロビーで選んだシェーダーと MME を引き継ぎます**: ロビーでキャラクターに選んだシェーダーパック（パラメーター、マテリアル別設定を含む）と MME エフェクトが、スタジオに持ち込んでもそのまま使われます。保存済みのプロジェクトは元の設定のままです。
- **スタジオ: 音量ポップアップの改善**: 読み込んだオーディオファイル名、出力レベルメーター、ミュートボタンを表示し、音量を直接入力できます。
- **スタジオ: カメラ距離の連動**: カメラキーの距離欄の横にある連動ボタンをオンにすると、距離を変えてもカメラ位置はそのままで、注視点が視線方向に動きます。
- **スタジオ: リボンから設定を開く**: スタジオのリボンからも設定ポップアップを開けます。
- **スタジオ: VMD 読み込み時にマージ／置き換えを選択**: すでにキーがあるモデルやカメラに VMD を読み込むと、マージするかクリアして読み込むかを確認します。

### 🐞 修正と改善
- **ライトの多いステージのパストレーシング・GI レンダーのノイズを大幅に削減**: シェーディング点に実際に届くライトと発光面を優先してサンプリングするため、きらきらしたノイズがずっと少なくなりました。
- **ライトの多いステージでライトがブロック状に抜ける問題を修正**: ライトが 16 個を超えるステージで、画面の一部が別の領域のライトリストを読んでいました（ボリューメトリックフォグを含む）。
- **ラスターでも平らなガラスにシーンが映ります**: 透過マテリアルの平らなガラスがシーンを反射します。
- **RT 反射がすべてのライトを映します**: 反射先の表面が最初の 64 個のライトしか受けていなかった制限を 256 個に増やしました。
- **ステージ制作: 発光強度だけのマテリアルルールが正しく動作**: 発光が消えていた問題を修正し、マテリアル本来の発光に強度を掛けます。
- **非常に長いテクスチャを使うモデルを読み込めます**: 一辺が 16384 px を超える画像は自動で縮小して読み込みます（例: 40000 × 30 のテクスチャを使う観覧車）。
- **モデルの読み込み失敗でデバイスエラーになる問題を修正**: 失敗した部分だけが除かれ、残りは正常に読み込まれます。
- **スタジオのライト・小物欄の元に戻すが正確に**: ドラッグや直接入力した値が 1 回の元に戻すで戻ります。

### 🙏 貢献
- ライブラリの並べ替え、音量ポップアップ、カメラ距離の連動、シェーダー／MME の引き継ぎ、リボンの設定ボタン（issue #43）、長いテクスチャとモデルアップロードの修正は quasiquiescent さんの提案と貢献です。ありがとうございます！

### 📦 お知らせ
- 自動アップデートで入手できます（変更されたファイルだけをダウンロードします）。
- アップデート直後の初回起動はシェーダーを再コンパイルするため、いつもより時間がかかります。

## 简体中文
### ✨ 新功能
- **资源库排序**：大厅资源库可以按名称（自然排序，"Orbit 2" 排在 "Orbit 10" 之前）或最近使用排序。角色、舞台、歌曲标签页与工作室的资源库添加窗口共用此设置。
- **工作室：保留大厅中选择的着色器和 MME**：在大厅为角色选择的着色器包（含参数和按材质设置）与 MME 效果，带入工作室后会保持不变。已保存的项目沿用自己的设置。
- **工作室：音量弹窗改进**：显示已加载的音频文件名、输出电平表和静音按钮，并可直接输入音量值。
- **工作室：相机距离联动**：打开相机关键帧距离栏旁的联动按钮后，修改距离时相机位置保持不动，目标点沿视线方向移动。
- **工作室：从功能区打开设置**：工作室功能区也可以打开设置弹窗。
- **工作室：导入 VMD 时选择合并或替换**：向已有关键帧的模型或相机导入 VMD 时，会询问合并还是清空后导入。

### 🐞 修复与改进
- **多光源舞台的路径追踪与 GI 渲染噪点大幅减少**：采样时优先选择真正照到着色点的光源和发光面，闪烁噪点明显减少。
- **修复多光源舞台上光照成块缺失的问题**：光源超过 16 个的舞台上，画面部分区域读取了其他区域的光源列表（包括体积雾）。
- **光栅渲染中平面玻璃也能反射场景**：透射材质的平面玻璃现在会反射场景。
- **RT 反射可以看到所有光源**：反射表面原先只受前 64 个光源照亮，上限现提高到 256 个。
- **舞台制作：仅指定发光强度的材质规则正常工作**：修复了发光被关闭的问题，现在会按强度缩放材质自身的发光。
- **可以加载使用超长纹理的模型**：边长超过 16384 px 的图像会自动缩小后加载（例如使用 40000 × 30 纹理的摩天轮）。
- **修复模型加载失败时设备出错卡住的问题**：只跳过失败的部分，其余部分正常加载。
- **工作室灯光与道具栏的撤销更准确**：拖动或直接输入的值可以一次撤销。

### 🙏 致谢
- 资源库排序、音量弹窗、相机距离联动、着色器／MME 保留、功能区设置按钮（issue #43）以及超长纹理和模型上传的修复，均由 quasiquiescent 提出并贡献。谢谢！

### 📦 说明
- 可通过自动更新获取（只下载有变更的文件）。
- 更新后首次启动会重新编译着色器，耗时比平时更长。
