#!/usr/bin/env bash
# AirMirror Mac App Store 签名(沙盒)+ pkg 打包
#
# 前置条件:
#   1. 钥匙串中有 "Apple Distribution: <name> (<TeamID>)" 证书
#   2. Mac App Development / Mac App Store provisioning profile 已下载到
#      native/com.airmirror.app.provisionprofile(开发者后台生成)
#   3. 先运行 ./build.sh mac 生成 publish/AirMirror.app
#
# 用法:
#   ./build.sh mac && ./sign-mas.sh                    # 沙盒签名 + 本地测试
#   ./sign-mas.sh --pkg                                # 同时打 pkg(上传用)
#
# 环境变量覆盖:
#   SIGN_IDENTITY="Apple Distribution: ..."  签名证书(默认自动探测)
#   PROFILE=native/com.airmirror.app.provisionprofile
set -euo pipefail
cd "$(dirname "$0")"

APP=publish/AirMirror.app
HELPER_ENTITLEMENTS=entitlements-mas-helper.plist
ENTITLEMENTS=entitlements-mas.plist
PROFILE="${PROFILE:-native/airmirror-mas.provisionprofile}"
MAKE_PKG=0
[[ "${1:-}" == "--pkg" ]] && MAKE_PKG=1

SIGN_IDENTITY="${SIGN_IDENTITY:-}"
if [[ -z "$SIGN_IDENTITY" ]]; then
    if [[ $MAKE_PKG -eq 1 ]]; then
        SIGN_IDENTITY=$(security find-identity -v -p codesigning \
            | awk -F'"' '/Apple Distribution/ {print $2; exit}')
    else
        # 本地沙盒测试用团队名下的 Apple Development 证书(profile 内含)
        SIGN_IDENTITY=$(security find-identity -v -p codesigning \
            | awk -F'"' '/Apple Development/ {print $2; exit}')
    fi
    [[ -n "$SIGN_IDENTITY" ]] || { echo "错误: 钥匙串中找不到签名证书" >&2; exit 1; }
fi
[[ "$PROFILE" == "none" || -f "$PROFILE" ]] || { echo "错误: 缺少 provisioning profile: $PROFILE" >&2; exit 1; }
[[ -d "$APP" ]] || { echo "错误: 没有 $APP,先运行 ./build.sh mac" >&2; exit 1; }

echo "签名证书: $SIGN_IDENTITY"

# 嵌入 profile(正式分发/上传需要)。本地沙盒功能测试若签名证书与 profile
# 内证书指纹不匹配(例如 Xcode 在服务器侧新签的开发证书私钥尚未同步),
# 可用 PROFILE=none 跳过嵌入——沙盒功能不受影响,仅 profile 校验被绕过。
if [[ "$PROFILE" != "none" ]]; then
    echo "profile:  $PROFILE"
    cp "$PROFILE" "$APP/Contents/embedded.provisionprofile"
    # 把 profile 里的 application-identifier / team-identifier 合并进签名
    # entitlements——缺失会导致 TestFlight 警告 90886。
    # 团队 ID 固定为 5DF5Z5B263(profile 提取失败时也能工作)。
    TEAM_ID=5DF5Z5B263
    APP_ID="$TEAM_ID.com.airmirror.app"
    ENTITLEMENTS=/tmp/airmirror-entitlements.$$.plist
    cp entitlements-mas.plist "$ENTITLEMENTS"
    /usr/libexec/PlistBuddy -c "Add :com.apple.application-identifier string $APP_ID" "$ENTITLEMENTS"
    /usr/libexec/PlistBuddy -c "Add :com.apple.developer.team-identifier string $TEAM_ID" "$ENTITLEMENTS"
    /usr/libexec/PlistBuddy -c "Add :keychain-access-groups array" "$ENTITLEMENTS"
    /usr/libexec/PlistBuddy -c "Add :keychain-access-groups:0 string $TEAM_ID.*" "$ENTITLEMENTS"
else
    echo "profile:  (跳过嵌入,纯沙盒功能测试)"
fi

# 先内后外:重签所有嵌套动态库与可执行文件(GStreamer/Homebrew 库的原始
# 签名 Team ID 不同,必须统一为我们的分发证书)。
# App Store 校验包内每个可执行文件(含 gst-plugin-scanner 等辅助进程)
# 都必须带沙盒 entitlement。helper 只保留基础沙盒权限，不继承主 App 的
# network.server/client 或 application-identifier，避免无对应功能的权限声明
# 以及没有配套 profile 时触发 TestFlight 警告 90885。
find "$APP" -type f \( -name "*.dylib" -o -perm +111 \) | while read -r f; do
    case "$f" in
        *.dylib)
            codesign --force --timestamp --sign "$SIGN_IDENTITY" "$f" 2>/dev/null || true
            ;;
        *)
            codesign --force --timestamp --entitlements "$HELPER_ENTITLEMENTS" \
                --sign "$SIGN_IDENTITY" "$f" 2>/dev/null || true
            ;;
    esac
done

# 主 app 携带沙盒 entitlements
codesign --force --timestamp \
    --entitlements "$ENTITLEMENTS" \
    --sign "$SIGN_IDENTITY" "$APP"
codesign --verify --deep --strict --verbose=1 "$APP"

echo "==> 沙盒签名完成: $APP"
echo "    本地测试: open $APP (沙盒生效,配置目录在 ~/Library/Containers/com.airmirror.app/)"

if [[ $MAKE_PKG -eq 1 ]]; then
    # 上传用 pkg 需用 "3rd Party Mac Developer Installer" 证书;
    # 没有的话 productbuild 会用 distribution 证书,Transporter 会提示
    INSTALLER=$(security find-identity -v -p basic \
        | awk -F'"' '/3rd Party Mac Developer Installer|Apple Distribution Installer/ {print $2; exit}')
    PKG=publish/AirMirror-mas.pkg
    rm -f "$PKG"
    if [[ -n "$INSTALLER" ]]; then
        productbuild --component "$APP" /Applications --sign "$INSTALLER" "$PKG"
    else
        echo "提示: 未找到安装器证书,尝试用分发证书签名 pkg(Transporter 可能要求单独的安装器证书)"
        productbuild --component "$APP" /Applications --sign "$SIGN_IDENTITY" "$PKG"
    fi
    echo "==> pkg 完成: $PKG (用 Transporter 或 xcrun altool 上传)"
fi
