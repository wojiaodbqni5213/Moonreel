// Moonreel iOS — 存档同步界面（端到端加密）：传输方式选择 / 配置校验 / 测试连接 / 口令 / 加密自检 / 上传备份 / 拉取并导入
// R11-17：WebDAV 与 S3 兼容存储为真实网络传输（只在用户点按按钮时发起请求，且只传 .mrsync 密文）。
// R12-19：局域网直连为真实点对点传输（Bonjour/UDP 发现对端 + TCP 分块；可把本机手动开启为局域网主机）；所有网络动作只在用户点按时发生。
// 镜像文件夹只写 Moonreel 自己的 Documents/SyncMirror 与钥匙串。
import SwiftUI
import UIKit

struct SaveSyncView: View {
    let fixedGame: VGToolGame?

    @State private var games: [VGToolGame] = []
    @State private var selectedRoot: String = ""
    @State private var sets: [VGSaveSet] = []
    @State private var remoteItems: [VGSyncRemoteItem] = []
    @State private var config = VGSyncConfig()
    @State private var secretInput = ""
    @State private var hasStoredSecret = false
    @State private var passphrase = ""
    @State private var rememberPassphrase = false
    @State private var busyText: String?
    @State private var notice: String?
    @State private var errorText: String?
    @State private var probeText: String?
    @State private var configErrors: [String] = []
    @State private var selfTestItems: [VGSyncSelfTestItem] = []
    @State private var selfTestRan = false
    @State private var lanPeers: [VGSyncLANPeer] = []
    @State private var lanDiscovering = false
    @State private var lanPeersSearched = false
    @State private var lanHostRunning = false
    @State private var lanHostBusy = false

    init(game: VGToolGame?) {
        self.fixedGame = game
        _selectedRoot = State(initialValue: game?.root ?? "")
    }

    private var selectedGame: VGToolGame? {
        return games.first(where: { $0.root == selectedRoot })
    }

    private var selectedGameKey: String {
        guard let game = selectedGame else { return "" }
        return VGToolbox.gameKey(for: game.root)
    }

    private var mirrorDirectoryText: String {
        let rel = config.remotePath.trimmingCharacters(in: .whitespacesAndNewlines)
        return "Documents/SyncMirror/" + (rel.isEmpty ? "moonreel-saves" : rel) + "/"
    }

    var body: some View {
        List {
            introSection
            statusSection
            gameSection
            providerSection
            passphraseSection
            selfTestSection
            backupSection
            remoteSection
            honestySection
        }
        .tint(VGToolPalette.accent)
        .navigationTitle("跨设备同步")
        .navigationBarTitleDisplayMode(.inline)
        .onAppear { load() }
        .onDisappear {
            // 离开本页即停止局域网主机监听（不后台常驻、不偷偷联网）
            if VGSyncLANHost.shared.running {
                VGSyncLANHost.shared.stop()
                VGLog.write("save.sync.lan.ui host=off reason=leave")
            }
            lanHostRunning = false
        }
    }

    // MARK: - 分区

    private var introSection: some View {
        Section {
            HStack(alignment: .top, spacing: 10) {
                Image(systemName: "lock.shield.fill").foregroundStyle(VGToolPalette.accent)
                Text("备份先在本机打包并用同步口令加密，只有密文（.mrsync）离开设备：密钥由口令经 PBKDF2-HMAC-SHA256 派生，内容用 AES-256-GCM 加密与认证。服务器、网盘或对端拿不到口令，也看不到存档内容。")
                    .font(.footnote.weight(.semibold))
                    .foregroundStyle(VGToolPalette.ink)
                    .fixedSize(horizontal: false, vertical: true)
            }
            .padding(10)
            .frame(maxWidth: .infinity, alignment: .leading)
            .background(VGToolPalette.warm, in: RoundedRectangle(cornerRadius: 12))
        } header: {
            Text("端到端加密")
        }
    }

    @ViewBuilder
    private var statusSection: some View {
        if busyText != nil || notice != nil || errorText != nil || !configErrors.isEmpty {
            Section {
                if let text = busyText {
                    HStack(spacing: 10) {
                        ProgressView()
                        Text(text).font(.footnote).foregroundStyle(VGToolPalette.ink)
                    }
                }
                if let text = notice {
                    Label(text, systemImage: "checkmark.circle.fill")
                        .font(.footnote)
                        .foregroundStyle(Color(red: 0.22, green: 0.48, blue: 0.26))
                        .fixedSize(horizontal: false, vertical: true)
                }
                if let text = errorText {
                    Label(text, systemImage: "exclamationmark.triangle.fill")
                        .font(.footnote)
                        .foregroundStyle(Color.red.opacity(0.85))
                        .fixedSize(horizontal: false, vertical: true)
                }
                ForEach(Array(configErrors.enumerated()), id: \.offset) { pair in
                    Label(pair.element, systemImage: "exclamationmark.circle.fill")
                        .font(.footnote)
                        .foregroundStyle(Color.red.opacity(0.85))
                        .fixedSize(horizontal: false, vertical: true)
                }
            } header: {
                if !configErrors.isEmpty { Text("配置校验未通过") }
            }
        }
    }

    private var gameSection: some View {
        Section {
            if fixedGame != nil {
                if let game = selectedGame {
                    VStack(alignment: .leading, spacing: 3) {
                        Text(game.displayTitle)
                            .font(.subheadline.weight(.semibold))
                            .foregroundStyle(VGToolPalette.ink)
                        Text(game.engineName + " · " + game.dirName)
                            .font(.caption)
                            .foregroundStyle(.secondary)
                            .lineLimit(1)
                    }
                }
            } else if games.isEmpty {
                Text("游戏库还是空的：导入游戏后再来同步备份。")
                    .font(.footnote)
                    .foregroundStyle(.secondary)
            } else {
                Picker("游戏", selection: $selectedRoot) {
                    ForEach(games) { game in
                        Text(game.displayTitle).tag(game.root)
                    }
                }
                .onChange(of: selectedRoot) { _ in
                    reloadSets()
                }
            }
        } header: {
            Text("要同步的游戏")
        } footer: {
            Text("远程文件按「游戏键__存档集名.mrsync」命名；下载后会解密并导入为新的备份存档集，仍需回到存档管理点「恢复到游戏」才会写回存档。")
        }
    }

    private var providerSection: some View {
        Section {
            Picker("传输方式", selection: Binding(get: { config.kind }, set: { next in
                config.kind = next
                selfTestRan = false
                probeText = nil
                configErrors = []
                secretInput = ""
                hasStoredSecret = VGSyncKeychain.hasStoredSecret(for: next)
            })) {
                ForEach(VGSyncProviderKind.allCases, id: \.self) { kind in
                    Text(kind.title).tag(kind)
                }
            }
            .pickerStyle(.menu)
            .frame(minHeight: 36)
            Text(config.kind.detail)
                .font(.caption)
                .foregroundStyle(.secondary)
                .fixedSize(horizontal: false, vertical: true)

            TextField("远程路径（子目录，如 moonreel-saves）", text: $config.remotePath)
                .textInputAutocapitalization(.never)
                .autocorrectionDisabled()
                .accessibilityLabel("远程路径")

            switch config.kind {
            case .localFolder:
                LabeledContent("镜像目录", value: mirrorDirectoryText)
                    .font(.caption)
            case .webdav:
                TextField("WebDAV 服务地址（https://…/dav 根路径/）", text: $config.endpoint)
                    .textInputAutocapitalization(.never)
                    .autocorrectionDisabled()
                    .keyboardType(.URL)
                    .accessibilityLabel("WebDAV 服务地址")
                TextField("用户名（非机密；如 Nextcloud 账号名）", text: $config.accessKeyId)
                    .textInputAutocapitalization(.never)
                    .autocorrectionDisabled()
                    .accessibilityLabel("WebDAV 用户名")
                SecureField(hasStoredSecret ? "远程密钥 / 应用密码（已存钥匙串；留空保持不变）" : "远程密钥 / 应用密码（存钥匙串）", text: $secretInput)
                    .textInputAutocapitalization(.never)
                    .autocorrectionDisabled()
                    .accessibilityLabel("WebDAV 远程密钥")
            case .s3:
                TextField("S3 端点（https://s3.<区域>.amazonaws.com 或 R2/MinIO 地址）", text: $config.endpoint)
                    .textInputAutocapitalization(.never)
                    .autocorrectionDisabled()
                    .keyboardType(.URL)
                    .accessibilityLabel("S3 端点")
                TextField("桶名（bucket，小写字母/数字/连字符/点）", text: $config.bucket)
                    .textInputAutocapitalization(.never)
                    .autocorrectionDisabled()
                    .accessibilityLabel("S3 桶名")
                TextField("区域（region，如 us-east-1；R2 填 auto）", text: $config.region)
                    .textInputAutocapitalization(.never)
                    .autocorrectionDisabled()
                    .accessibilityLabel("S3 区域")
                TextField("Access Key ID（非机密）", text: $config.accessKeyId)
                    .textInputAutocapitalization(.never)
                    .autocorrectionDisabled()
                    .accessibilityLabel("Access Key ID")
                SecureField(hasStoredSecret ? "Secret Access Key（已存钥匙串；留空保持不变）" : "Secret Access Key（存钥匙串）", text: $secretInput)
                    .textInputAutocapitalization(.never)
                    .autocorrectionDisabled()
                    .accessibilityLabel("Secret Access Key")
            case .lan:
                Text("同一 Wi-Fi 下直连另一台 Moonreel：发现对端（Bonjour「_moonreel._sync._tcp」为主、UDP 47823 广播公告为回退）→ 用两端相同的同步口令做会话确认（口令不传输、不写日志）→ TCP 47822 分块收发 .mrsync 密文（256 KiB/块，单文件上限 64 MB）。对端只拿到密文。所有网络动作只在你点按下方按钮时发生。")
                    .font(.caption)
                    .foregroundStyle(.secondary)
                    .fixedSize(horizontal: false, vertical: true)
                TextField("局域网对端（留空=自动发现；或 主机:端口 / bonjour:设备名）", text: $config.endpoint)
                    .textInputAutocapitalization(.never)
                    .autocorrectionDisabled()
                    .keyboardType(.URL)
                    .accessibilityLabel("局域网对端地址")
                HStack(spacing: 8) {
                    Button {
                        findLANPeers()
                    } label: {
                        Label(lanDiscovering ? "正在寻找局域网对端…" : "寻找局域网对端", systemImage: "dot.radiowaves.left.and.right")
                            .font(.footnote.weight(.semibold))
                            .frame(minHeight: 40)
                    }
                    .buttonStyle(.bordered)
                    .disabled(busyText != nil || lanDiscovering || lanHostBusy)
                    .accessibilityLabel("寻找局域网对端")

                    Button {
                        toggleLANHost()
                    } label: {
                        Label(lanHostBusy ? "请稍候…" : (lanHostRunning ? "关闭局域网主机" : "开启本机为局域网主机"), systemImage: lanHostRunning ? "stop.circle" : "antenna.radiowaves.left.and.right")
                            .font(.footnote.weight(.semibold))
                            .frame(minHeight: 40)
                    }
                    .buttonStyle(.bordered)
                    .disabled(busyText != nil || lanHostBusy)
                    .accessibilityLabel(Text(lanHostRunning ? "关闭局域网主机" : "开启本机为局域网主机"))
                }
                if lanHostRunning {
                    Text("本机正作为局域网主机（TCP 47822，Bonjour「_moonreel._sync._tcp」）：同一 Wi-Fi 下的对端输入同一同步口令后即可发现并连接本机。对端上传的 .mrsync 密文保存在本机 Documents/SyncMirror/LANShare/；点「关闭局域网主机」或离开本页立即停止监听。")
                        .font(.caption)
                        .foregroundStyle(VGToolPalette.accentDeep)
                        .fixedSize(horizontal: false, vertical: true)
                }
                ForEach(Array(lanPeers.enumerated()), id: \.offset) { pair in
                    Button {
                        config.endpoint = pair.element.endpointText
                        probeText = nil
                        errorText = nil
                        notice = "已选中局域网对端「" + pair.element.name + "」（" + pair.element.via + " · " + pair.element.host + ":" + String(pair.element.port) + "）；点「保存同步设置」后即可「测试连接」或刷新远程列表。"
                    } label: {
                        HStack(spacing: 8) {
                            VStack(alignment: .leading, spacing: 2) {
                                Text(pair.element.name)
                                    .font(.footnote.weight(.semibold))
                                    .foregroundStyle(VGToolPalette.ink)
                                    .lineLimit(1)
                                Text(pair.element.via + " · " + pair.element.host + ":" + String(pair.element.port))
                                    .font(.caption2)
                                    .foregroundStyle(.secondary)
                                    .lineLimit(1)
                            }
                            Spacer(minLength: 4)
                            Image(systemName: config.endpoint == pair.element.endpointText ? "checkmark.circle.fill" : "circle")
                                .foregroundStyle(VGToolPalette.accent)
                        }
                    }
                    .buttonStyle(.plain)
                    .accessibilityLabel("选择局域网对端 " + pair.element.name)
                }
                if lanPeersSearched && lanPeers.isEmpty && !lanDiscovering {
                    Text("没有发现局域网对端：请确认对端已开启「局域网主机」、两台设备在同一 Wi-Fi；仍找不到时可在「局域网对端」里直接填对端的「主机:端口」。")
                        .font(.caption)
                        .foregroundStyle(.secondary)
                        .fixedSize(horizontal: false, vertical: true)
                }
            }

            Button {
                saveConfig()
            } label: {
                Label("保存同步设置", systemImage: "tray.and.arrow.down")
                    .font(.footnote.weight(.semibold))
                    .frame(minHeight: 40)
            }
            .buttonStyle(.bordered)
            .disabled(busyText != nil)
            .accessibilityLabel("保存同步设置")

            Button {
                probeConnection()
            } label: {
                Label("测试连接", systemImage: "network")
                    .font(.footnote.weight(.semibold))
                    .frame(minHeight: 40)
            }
            .buttonStyle(.bordered)
            .disabled(busyText != nil)
            .accessibilityLabel("测试连接")

            if let text = probeText {
                Text(text)
                    .font(.caption)
                    .foregroundStyle(VGToolPalette.accentDeep)
                    .fixedSize(horizontal: false, vertical: true)
            }
        } header: {
            Text("传输方式与地址")
        } footer: {
            Text("镜像文件夹只写本机 Documents/SyncMirror；WebDAV 与 S3 兼容存储是真实 HTTPS 传输；局域网直连是真实点对点传输（Bonjour/UDP 发现 + TCP 47822 分块，两端用同一同步口令做会话确认，只收发 .mrsync 密文）。网络动作只在你点「测试连接 / 刷新远程列表 / 加密上传 / 下载并导入 / 寻找局域网对端 / 开启局域网主机」时发生。WebDAV/S3 只支持 https 地址；用户名/Access Key ID 不是机密，密钥只存钥匙串；同步口令不传输、不写日志。")
        }
    }

    private var passphraseSection: some View {
        Section {
            SecureField("同步口令（至少 8 个字符更稳妥）", text: $passphrase)
                .textInputAutocapitalization(.never)
                .autocorrectionDisabled()
                .accessibilityLabel("同步口令")
            Toggle("在钥匙串中记住口令", isOn: $rememberPassphrase)
            Text("口令提示：其他设备要解密，必须输入同一口令（区分大小写与全半角，建议用长句或密码管理器生成）。口令只在旧设备的同步设置里保存于本机钥匙串；忘记口令后密文无法恢复。")
                .font(.caption)
                .foregroundStyle(.secondary)
                .fixedSize(horizontal: false, vertical: true)
        } header: {
            Text("同步口令")
        } footer: {
            Text("口令不上传、不写日志；加密信封记录 PBKDF2 迭代次数与随机盐，每套备份使用独立盐值与随机 nonce。")
        }
    }

    private var selfTestSection: some View {
        Section {
            Button {
                runSelfTest()
            } label: {
                Label("运行加密自检", systemImage: "checkmark.shield")
                    .font(.footnote.weight(.semibold))
                    .frame(minHeight: 40)
            }
            .buttonStyle(.bordered)
            .disabled(busyText != nil)
            .accessibilityLabel("运行加密自检")
            if selfTestRan {
                ForEach(Array(selfTestItems.enumerated()), id: \.offset) { pair in
                    HStack(spacing: 8) {
                        Image(systemName: pair.element.ok ? "checkmark.circle.fill" : "xmark.octagon.fill")
                            .font(.caption)
                            .foregroundStyle(pair.element.ok ? Color(red: 0.22, green: 0.48, blue: 0.26) : Color.red.opacity(0.85))
                        VStack(alignment: .leading, spacing: 2) {
                            Text(pair.element.name)
                                .font(.caption.weight(.semibold))
                                .foregroundStyle(VGToolPalette.ink)
                            if !pair.element.detail.isEmpty {
                                Text(pair.element.detail)
                                    .font(.caption2.monospaced())
                                    .foregroundStyle(.secondary)
                                    .lineLimit(1)
                            }
                        }
                    }
                }
                let passed = selfTestItems.filter { $0.ok }.count
                Text("自检通过 " + String(passed) + "/" + String(selfTestItems.count) + " 项（纯本机，不联网）")
                    .font(.caption)
                    .foregroundStyle(passed == selfTestItems.count ? VGToolPalette.accentDeep : Color.red.opacity(0.85))
            }
        } header: {
            Text("加密自检")
        } footer: {
            Text("包含 PBKDF2-HMAC-SHA256 标准测试向量、Python 参考实现生成的跨语言固定信封、AES-256-GCM 往返，以及错口令、篡改密文、篡改信封头必须被拒绝的检查；R12-19 起追加局域网直连纯逻辑用例（帧编解码固定帧、256 KiB 分块/重组、分块异常拒绝、会话确认跨实现固定向量、错口令/换挑战/域分离、发现公告与对端地址解析），不打开任何套接字。")
        }
    }

    @ViewBuilder
    private var backupSection: some View {
        Section {
            if selectedGame == nil {
                Text("先选择游戏。")
                    .font(.footnote)
                    .foregroundStyle(.secondary)
            } else if sets.isEmpty {
                Text("这个游戏还没有备份存档集。请先到「存档管理」创建备份（可先点「固定」保护重要进度），再回来上传。")
                    .font(.footnote)
                    .foregroundStyle(.secondary)
                    .fixedSize(horizontal: false, vertical: true)
            } else {
                ForEach(sets) { set in
                    HStack(spacing: 8) {
                        VStack(alignment: .leading, spacing: 2) {
                            HStack(spacing: 4) {
                                if set.pinned {
                                    Image(systemName: "pin.fill").font(.caption2).foregroundStyle(VGToolPalette.accent)
                                }
                                Text(set.name)
                                    .font(.footnote.weight(.semibold))
                                    .foregroundStyle(VGToolPalette.ink)
                                    .lineLimit(1)
                            }
                            Text(set.createdAtText + " · " + VGToolbox.bytesText(set.byteCount))
                                .font(.caption2)
                                .foregroundStyle(.secondary)
                        }
                        Spacer(minLength: 4)
                        Button {
                            upload(set)
                        } label: {
                            Label("加密上传", systemImage: "arrow.up.doc")
                                .font(.caption.weight(.semibold))
                                .frame(minHeight: 36)
                        }
                        .buttonStyle(.bordered)
                        .disabled(busyText != nil)
                        .accessibilityLabel("加密上传存档集 " + set.name)
                    }
                }
            }
        } header: {
            Text("上传本地备份（仅密文）")
        } footer: {
            Text("上传 = 打成存储模式 zip → 本机加密 → 写 .mrsync。同名远程文件会被新密文覆盖（每次随机盐与 nonce，密文不同）；本地原备份不变。")
        }
    }

    @ViewBuilder
    private var remoteSection: some View {
        Section {
            Button {
                refreshRemote()
            } label: {
                Label("刷新远程列表", systemImage: "arrow.clockwise")
                    .font(.footnote.weight(.semibold))
                    .frame(minHeight: 40)
            }
            .buttonStyle(.bordered)
            .disabled(busyText != nil)
            .accessibilityLabel("刷新远程列表")

            if remoteItems.isEmpty {
                Text(remoteEmptyText)
                    .font(.footnote)
                    .foregroundStyle(.secondary)
                    .fixedSize(horizontal: false, vertical: true)
            } else {
                ForEach(remoteItems) { item in
                    HStack(spacing: 8) {
                        VStack(alignment: .leading, spacing: 2) {
                            Text(item.name)
                                .font(.caption.weight(.semibold))
                                .foregroundStyle(VGToolPalette.ink)
                                .lineLimit(1)
                                .truncationMode(.middle)
                            Text(VGToolbox.bytesText(item.byteCount) + " · " + VGToolbox.dateTimeText(item.modified.map { Date(timeIntervalSince1970: $0) }) + " · 密文")
                                .font(.caption2)
                                .foregroundStyle(.secondary)
                        }
                        Spacer(minLength: 4)
                        if canImport(item) {
                            Button {
                                downloadAndImport(item)
                            } label: {
                                Label("下载并导入", systemImage: "arrow.down.doc")
                                    .font(.caption.weight(.semibold))
                                    .frame(minHeight: 36)
                            }
                            .buttonStyle(.bordered)
                            .disabled(busyText != nil)
                            .accessibilityLabel("下载并解密导入 " + item.name)
                        } else {
                            Text("非当前游戏")
                                .font(.caption2)
                                .foregroundStyle(.secondary)
                        }
                    }
                }
            }
        } header: {
            Text("远程密文列表")
        } footer: {
            Text("只显示 .mrsync；下载后在本机用同步口令解密并校验摘要，再作为新备份存档集导入（不直接写游戏目录）。口令不对或密文被改动的文件会被拒绝。")
        }
    }

    private var remoteEmptyText: String {
        switch config.kind {
        case .localFolder: return "镜像目录里还没有 .mrsync 文件。"
        case .webdav, .s3: return "远程目录里还没有 .mrsync 文件（或尚未刷新 / 配置校验未通过）。"
        case .lan: return "还没有连上局域网对端，或对端目录里还没有 .mrsync 文件（先点「寻找局域网对端」或填对端地址，输入同步口令后再点「刷新远程列表」）。"
        }
    }

    private var honestySection: some View {
        Section {
            Text("已完成：本地多存档集、命名备份、固定备份与自动清理、导出/导入 zip、加密信封（.mrsync）、本机镜像文件夹传输、WebDAV（PROPFIND/PUT/GET/DELETE+MKCOL）、S3 兼容存储（AWS SigV4：ListObjectsV2/PUT/GET/DELETE），以及局域网直连（Bonjour「_moonreel._sync._tcp」/ UDP 47823 公告发现 + TCP 47822 分块 256 KiB、单文件上限 64 MB、同步口令 PBKDF2 会话确认；可手动开启本机为局域网主机）。\n网络范围：WebDAV/S3 只连你填写的 https 服务；局域网只在你点按按钮或开启主机时监听/连接同一 Wi-Fi 下的对端；对端只拿到 .mrsync 密文。\n未在真机验证：本机无 swiftc，协议实现用 Python 参考实现逐字节镜像测试（lan_ref.py），真机双机连接与编译待 GHA / 真机确认。")
                .font(.caption)
                .foregroundStyle(.secondary)
                .fixedSize(horizontal: false, vertical: true)
        } header: {
            Text("当前状态")
        }
    }

    // MARK: - 数据与操作

    private func load() {
        config = VGSyncConfigStore.load()
        if let fixed = fixedGame {
            games = [fixed]
            selectedRoot = fixed.root
        } else {
            games = VGToolbox.games()
            if selectedRoot.isEmpty { selectedRoot = games.first?.root ?? "" }
        }
        hasStoredSecret = VGSyncKeychain.hasStoredSecret(for: config.kind)
        if let stored = VGSyncKeychain.secret(account: VGSyncKeychain.passphraseAccount) {
            passphrase = stored
            rememberPassphrase = true
        }
        lanHostRunning = VGSyncLANHost.shared.running
        reloadSets()
        // 局域网直连不在进入页面时自动发现/连接：只保存状态，等用户点「寻找局域网对端 / 刷新远程列表」
        if config.kind != .lan {
            refreshRemote()
        } else {
            remoteItems = []
        }
    }

    private func reloadSets() {
        guard let game = selectedGame else {
            sets = []
            return
        }
        sets = VGSaveManager.listBackupSets(for: game.root)
    }

    private func clearStatus() {
        notice = nil
        errorText = nil
        probeText = nil
    }

    private func saveConfig() {
        clearStatus()
        let hasSecret = !secretInput.isEmpty || VGSyncKeychain.hasStoredSecret(for: config.kind)
        let problems = VGSyncValidation.configErrors(config, hasSecret: hasSecret)
        if !problems.isEmpty {
            configErrors = problems
            errorText = "同步设置未保存：请先修正配置校验问题。"
            VGLog.write("save.sync.config.invalid kind=\(config.kind.rawValue) problems=\(problems.count)")
            return
        }
        configErrors = []
        if let norm = VGSyncValidation.normalizedRemotePath(config.remotePath) {
            config.remotePath = norm
        }
        VGSyncConfigStore.save(config)
        if config.kind != .lan {
            if !secretInput.isEmpty {
                if VGSyncKeychain.setSecret(secretInput, for: config.kind) {
                    secretInput = ""
                } else {
                    errorText = "远程密钥写入钥匙串失败。"
                    return
                }
            }
            hasStoredSecret = VGSyncKeychain.hasStoredSecret(for: config.kind)
        }
        if rememberPassphrase && !passphrase.isEmpty {
            _ = VGSyncKeychain.setSecret(passphrase, account: VGSyncKeychain.passphraseAccount)
        } else if !rememberPassphrase {
            VGSyncKeychain.deleteSecret(account: VGSyncKeychain.passphraseAccount)
        }
        if config.kind == .lan {
            notice = "已保存同步设置：传输方式「局域网直连」，远程路径 " + config.remotePath + "。下一步：输入同步口令后点「寻找局域网对端」或「开启本机为局域网主机」，再「测试连接」。"
        } else {
            notice = "已保存同步设置：传输方式「" + config.kind.title + "」，远程路径 " + config.remotePath + "。"
        }
    }

    private func probeConnection() {
        clearStatus()
        let cfg = config
        let pass = passphrase
        let hasSecret = !secretInput.isEmpty || VGSyncKeychain.hasStoredSecret(for: cfg.kind)
        let problems = VGSyncValidation.configErrors(cfg, hasSecret: hasSecret)
        if !problems.isEmpty {
            configErrors = problems
            errorText = "配置校验未通过，未发起连接。"
            return
        }
        configErrors = []
        if cfg.kind != .lan && !secretInput.isEmpty && !VGSyncKeychain.hasStoredSecret(for: cfg.kind) {
            errorText = "请先点「保存同步设置」把远程密钥写入钥匙串，再测试连接。"
            return
        }
        busyText = "正在测试连接…"
        DispatchQueue.global(qos: .userInitiated).async {
            do {
                let msg = try VGSyncEngine.probe(config: cfg, password: pass)
                DispatchQueue.main.async {
                    busyText = nil
                    probeText = msg
                    notice = msg
                    VGLog.write("save.sync.probe kind=\(cfg.kind.rawValue) ok=1")
                }
            } catch {
                DispatchQueue.main.async {
                    busyText = nil
                    probeText = nil
                    errorText = error.localizedDescription
                    VGLog.write("save.sync.probe kind=\(cfg.kind.rawValue) ok=0")
                }
            }
        }
    }

    /// 局域网：「寻找局域网对端」= Bonjour 浏览 + UDP 广播公告（后台队列，超时约 3–5 秒）；只在用户点按时执行
    private func findLANPeers() {
        clearStatus()
        lanDiscovering = true
        lanPeersSearched = false
        let device = UIDevice.current.name
        DispatchQueue.global(qos: .userInitiated).async {
            let peers = VGSyncLANDiscovery.discover(timeout: 3, deviceName: device)
            DispatchQueue.main.async {
                lanDiscovering = false
                lanPeersSearched = true
                lanPeers = peers
                if peers.isEmpty {
                    errorText = "没有发现局域网对端：请确认对端已在本页开启「局域网主机」、两台设备在同一 Wi-Fi；仍找不到时可直接在「局域网对端」里填对端的「主机:端口」。"
                } else {
                    notice = "发现 " + String(peers.count) + " 个局域网对端：点选一个填入「局域网对端」。"
                }
                VGLog.write("save.sync.lan.ui discover peers=\(peers.count)")
            }
        }
    }

    /// 局域网：开启/关闭本机作为局域网主机（TCP 47822 + Bonjour「_moonreel._sync._tcp」）；口令不传输、不写日志
    private func toggleLANHost() {
        clearStatus()
        if VGSyncLANHost.shared.running {
            VGSyncLANHost.shared.stop()
            lanHostRunning = false
            notice = "已关闭局域网主机：本机不再监听任何端口。"
            VGLog.write("save.sync.lan.ui host=off")
            return
        }
        guard !passphrase.isEmpty else {
            errorText = "请先输入同步口令（两端必须相同），再开启局域网主机。"
            return
        }
        let pass = passphrase
        let device = UIDevice.current.name
        lanHostBusy = true
        DispatchQueue.global(qos: .userInitiated).async {
            do {
                try VGSyncLANHost.shared.start(passphrase: pass, deviceName: device)
                DispatchQueue.main.async {
                    lanHostBusy = false
                    lanHostRunning = true
                    notice = "局域网主机已开启：同一 Wi-Fi 下的对端可发现本机（Bonjour「_moonreel._sync._tcp」/ UDP 47823 公告，TCP 47822）。离开本页会自动关闭。"
                    VGLog.write("save.sync.lan.ui host=on")
                }
            } catch {
                DispatchQueue.main.async {
                    lanHostBusy = false
                    lanHostRunning = false
                    errorText = error.localizedDescription
                    VGLog.write("save.sync.lan.ui host=fail")
                }
            }
        }
    }

    private func runSelfTest() {
        clearStatus()
        busyText = "正在运行加密自检…"
        DispatchQueue.global(qos: .userInitiated).async {
            let items = VGSyncSelfTest.run()
            DispatchQueue.main.async {
                busyText = nil
                selfTestItems = items
                selfTestRan = true
                VGLog.write("save.sync.selftest passed=\(items.filter { $0.ok }.count) total=\(items.count)")
            }
        }
    }

    private func refreshRemote() {
        let cfg = config
        if !cfg.kind.isTransportReady {
            remoteItems = []
            return
        }
        let pass = passphrase
        if cfg.kind == .lan && pass.isEmpty {
            remoteItems = []
            errorText = "请先输入同步口令（局域网直连用它与对端做会话确认，口令不传输）。"
            return
        }
        DispatchQueue.global(qos: .userInitiated).async {
            do {
                let items = try VGSyncEngine.listRemote(config: cfg, password: pass)
                DispatchQueue.main.async {
                    remoteItems = items
                }
            } catch {
                DispatchQueue.main.async {
                    remoteItems = []
                    if busyText == nil { errorText = error.localizedDescription }
                }
            }
        }
    }

    private func upload(_ set: VGSaveSet) {
        clearStatus()
        guard let game = selectedGame else { return }
        guard passphrase.count >= 1 else {
            errorText = "请先输入同步口令。"
            return
        }
        guard config.kind.isTransportReady else {
            errorText = "「" + config.kind.title + "」尚未就绪；请改用镜像文件夹、WebDAV、S3 兼容存储或局域网直连。"
            return
        }
        let cfg = config
        let pass = passphrase
        let key = VGToolbox.gameKey(for: game.root)
        busyText = "正在加密并上传「" + set.name + "」…"
        DispatchQueue.global(qos: .userInitiated).async {
            do {
                let item = try VGSyncEngine.upload(set: set, gameKey: key, config: cfg, password: pass)
                DispatchQueue.main.async {
                    busyText = nil
                    let whereText = cfg.kind == .localFolder ? "镜像目录里只有密文。" : "远程只保存密文。"
                    notice = "已加密上传为 " + item.name + "（密文 " + VGToolbox.bytesText(item.byteCount) + "）；" + whereText
                    refreshRemote()
                }
            } catch {
                DispatchQueue.main.async {
                    busyText = nil
                    errorText = error.localizedDescription
                    VGLog.write("save.sync.upload.fail kind=\(cfg.kind.rawValue) set=\(set.name)")
                }
            }
        }
    }

    private func canImport(_ item: VGSyncRemoteItem) -> Bool {
        guard let game = selectedGame, !selectedGameKey.isEmpty else { return false }
        return item.name.hasPrefix(selectedGameKey + "__")
    }

    private func downloadAndImport(_ item: VGSyncRemoteItem) {
        clearStatus()
        guard let game = selectedGame else { return }
        guard !passphrase.isEmpty else {
            errorText = "请先输入同步口令。"
            return
        }
        let cfg = config
        let pass = passphrase
        busyText = "正在下载并解密 " + item.name + "…"
        DispatchQueue.global(qos: .userInitiated).async {
            do {
                let out = try VGSyncEngine.downloadAndImport(name: item.name, game: game, config: cfg, password: pass)
                DispatchQueue.main.async {
                    busyText = nil
                    notice = "已解密并导入为备份存档集「" + (out.setName ?? "?") + "」（" + String(out.fileCount) + " 个文件）；到存档管理点「恢复到游戏」才会写回。"
                    reloadSets()
                }
            } catch {
                DispatchQueue.main.async {
                    busyText = nil
                    errorText = error.localizedDescription
                }
            }
        }
    }
}
