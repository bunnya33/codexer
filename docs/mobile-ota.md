# FrogCoder 手机热更新

FrogCoder 通过当前登录的 Relay 获取签名更新。iOS 和 Android 均可用 HTTP 或 HTTPS。App 从内置证书校验更新清单，并按清单中的 SHA-256 校验文件。每台 Relay 使用固定的更新地址，为每个平台和原生运行时提供一份最新的热更新。服务器升级后，手机可继续使用已经下载的更新。检查和下载由用户从「设置 → 更新与下载」发起。点「立即重启」会重新加载 App。点「下次启动」会继续当前操作，完全退出后重新打开 App 会加载已下载的内容。退出登录或重新登录会清除待启用的来源选择，App 启动使用本地缓存或安装包内的内容。

首次启用需要安装新版 IPA 或 APK。JavaScript、样式和随代码打包的资源可热更新。原生模块、应用图标、权限和系统配置变动需要发新版安装包。Android APK 继续使用原发布证书。iOS SideStore 续签按原周期进行。

## 首次启用

在构建机上生成并保管一套更新签名密钥。这个证书用于签发内容更新，IPA 和 APK 继续沿用各自的安装签名。公开证书需放在各构建机的同一相对路径，使原生包和后续发布使用同一个运行时指纹。

```sh
mkdir -p apps/mobile/.expo
mkdir -p "$HOME/.frogcoder-ota"
chmod 700 "$HOME/.frogcoder-ota"
(umask 077 && openssl req -new -x509 -newkey rsa:3072 -sha256 -nodes -days 3650 \
  -subj '/CN=FrogCoder OTA' -addext 'keyUsage=critical,digitalSignature' \
  -addext 'extendedKeyUsage=codeSigning' \
  -keyout "$HOME/.frogcoder-ota/private-key.pem" \
  -out "$HOME/.frogcoder-ota/certificate.pem")
cp "$HOME/.frogcoder-ota/certificate.pem" apps/mobile/.expo/ota-certificate.pem
export FROGCODER_UPDATE_CERT='.expo/ota-certificate.pem'
```

密钥只在发布机签名时使用。证书文件可以交给原生构建机，后续构建使用同一份证书。更换证书需要重新打包客户端。未提供证书时，构建的 App 会使用包内内容。安装包支持登录不同 Relay。更换 Relay 地址时，给新地址生成对应的签名清单。

在仓库根目录执行 `npm ci` 后，安装脚本会给 Expo Updates 应用 Relay 适配。Expo prebuild 会把更新配置写入新生成的原生工程。保留已有签名工程时，在 `apps/mobile` 执行对应的平台命令，再按原来的方式编译。首次启用时 iOS 还需要更新 Pods，Android 需要同步依赖及原生工程。

```sh
npx expo-updates configuration:syncnative --platform ios --workflow generic
npx expo-updates configuration:syncnative --platform android --workflow generic
```

原生构建和内容发布使用相同的 Expo 配置、证书相对路径和锁定依赖。生成目录里的原生代码变动应回到 Expo config plugin 或本地原生模块源码，供运行时指纹纳入计算。iOS 和 Android 分别计算指纹。

## 发布内容

部署带 `/v1/mobile-ota` 接口的 Relay。Android 和 iOS 的 Hermes 内容更新可以从同一台安装了仓库依赖的构建机发布。仓库根目录执行以下命令，也可用 `--platform ios` 或 `--platform android` 只发布一个平台。

```sh
export FROGCODER_UPDATE_PRIVATE_KEY="$HOME/.frogcoder-ota/private-key.pem"
node scripts/publish-mobile-ota.mjs --relay-url http://relay.example:8787 \
  --output-dir .local/ota-release/mobile-ota
```

脚本从目标 Relay 的 `/v1/mobile-ota/status` 读取更新来源编号，再导出 Hermes bundle 并签发清单。离线构建可用 `--source-version` 传入该编号。发布地址应与手机登录时填写的 Relay 地址一致。直接部署时，将产物放入 Relay 数据目录的 `mobile-ota/`。先复制 `assets/` 中的资源，再原子替换 `<更新来源编号>/ios/` 或 `<更新来源编号>/android/` 中对应指纹的 JSON 清单。资源按内容哈希命名，保留历史资源供已开始的下载继续使用。

Relay 首次启用固定地址时，沿用已有更新目录里版本号最高的目录，并将编号保存在 `mobile-ota/source.json`。空目录使用 `0.3.83` 作为兼容旧版 App 的编号。后续升级和恢复备份时，随数据目录一起保留这份文件。清单 URL 继续使用 `relayVersion` 参数供已安装的 App 读取，实际服务器版本从 `/health` 查看。

客户端按系统和指纹匹配，安装包仅接收与其原生接口兼容的更新。首次发布应在对应安装包构建完成之后进行，使清单时间晚于内置版本。

## 在管理后台发布

发布脚本加上 `--archive-dir .local/ota-release/packages`，会用系统的 `tar` 为每个平台额外生成一份 `.tar.gz`。`--release-label` 可以给更新设置一个便于查看的版本名称，例如 `2026.11.18.1`。归档包含签名清单、资源和用于检查归档签名的公共证书。私钥留在构建机，手机仍以安装包内置的证书验签。

管理员打开「客户端更新 → 热更新」，选择归档并点「上传并发布」。归档及解压后的数据各限 128 MiB，归档须匹配这台 Relay 的更新来源。后台校验清单签名和资源哈希后，替换对应平台和运行时的生效更新。使用原脚本直接部署的清单也会出现在列表中。

下架会停止向设备提供对应清单，并保留资源供已经开始的下载使用。已经安装更新的设备可能继续运行该内容。回滚时使用同一原生基线重新签发确认过的旧内容，再上传新的归档。发布、下架和回滚即时生效。

Relay 0.3.75 起也支持用现有发布授权运行 `npm run server:deploy -- publish-ota --archive <归档> --apply`。发布工具需要 `clients:read` 和 `clients:write`。[命令行发布流程](server-deploy.md#发布手机热更新)

构建和发布均使用仓库安装的工具，手机端直接连接配置的 Relay，无需 Expo 云服务或账号。
