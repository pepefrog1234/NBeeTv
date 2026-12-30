// 配對資料與條款同意紀錄由 MuseNotifier 管理，通知設定隨配對保存，圖片與呼號的授權僅限本次執行。
import SwiftUI

struct MuseSettingsView: View {
    @ObservedObject var muse: MuseNotifier
    @State private var sdkToken = ""
    @State private var confirmUnpair = false
    @State private var confirmChatChange = false
    @State private var showingTerms = false

    var body: some View {
        VStack(alignment: .leading, spacing: 10) {
            // 升級前配對過的 Mac 即使尚未同意，也可以解除本機配對。
            if muse.paired { pairedDevice }
            if !muse.hasAcceptedTerms {
                detail(L("收到新圖時，可直接通知 Muse。通知預設關閉，首次使用前請先閱讀條款與資料使用說明。"))
                Button(L("查看條款與資料使用說明")) { showingTerms = true }
                    .buttonStyle(SmallButtonStyle())
            } else if muse.paired {
                notificationSettings
            } else if muse.pairing {
                pairing
            } else {
                setup
            }
            if !muse.notice.isEmpty {
                Text(muse.notice)
                    .font(Theme.ui(12)).foregroundColor(muse.failed ? Theme.tx : Theme.rx)
                    .fixedSize(horizontal: false, vertical: true)
            }
            if muse.hasAcceptedTerms && !muse.pairing {
                Button(L("查看條款與資料使用說明")) { showingTerms = true }
                    .buttonStyle(.plain).font(Theme.ui(12)).foregroundColor(Theme.rx)
            }
        }
        .frame(maxWidth: .infinity, alignment: .leading)
        .padding(.horizontal, 14).padding(.vertical, 12)
        .sheet(isPresented: $showingTerms) { MuseTermsView(muse: muse) }
        .alert(L("更換 Muse 通知對話？"), isPresented: $confirmChatChange) {
            Button(L("取消"), role: .cancel) {}
            Button(L("更換通知對話")) { muse.replaceNotificationChat() }
                .disabled(muse.busy || !muse.enabled)
        } message: {
            Text(L("更換後會清除待傳通知，下一次傳送時才會建立新的專用對話。原有對話和裝置配對會保留。"))
        }
        .onDisappear {
            sdkToken = ""
            if muse.pairing { muse.cancelPairing() }
        }
        .alert(L("解除這台 Mac 與 Muse 的配對？"), isPresented: $confirmUnpair) {
            Button(L("取消"), role: .cancel) {}
            Button(L("解除配對"), role: .destructive) { muse.unpair() }
        } message: {
            Text(L("通知會停止，這台 Mac 鑰匙圈中的配對資料也會刪除。請另在手機的 Muse 中移除裝置。"))
        }
    }

    private func detail(_ text: String, color: Color = Theme.secondary) -> some View {
        Text(text).font(Theme.ui(12)).foregroundColor(color)
            .fixedSize(horizontal: false, vertical: true)
    }

    private var setup: some View {
        let canPair = !sdkToken.trimmingCharacters(in: .whitespacesAndNewlines).isEmpty
        return VStack(alignment: .leading, spacing: 8) {
            detail(L("請用自己的 Muse 帳號申請 SDK 權杖。配對後仍須手動啟用通知。"))
            HStack(spacing: 14) {
                Text(L("個人 SDK 權杖")).font(Theme.ui(13, .semibold)).foregroundColor(Theme.text)
                Spacer(minLength: 0)
                Link(L("取得權杖"), destination: URL(string: "https://gadgets.muse.ai/settings/sdk-tokens")!)
                Link(L("SDK 條款"), destination: URL(string: "https://gadgets.muse.ai/sdk-terms")!)
            }
            .font(Theme.ui(12)).foregroundColor(Theme.rx)
            HStack(spacing: 10) {
                SecureField("", text: $sdkToken)
                    .textFieldStyle(.plain)
                    .font(Theme.mono(13))
                    .padding(.horizontal, 10).frame(height: 28)
                    .background(RoundedRectangle(cornerRadius: 6).fill(Theme.well))
                    .overlay(RoundedRectangle(cornerRadius: 6).strokeBorder(Theme.buttonRing))
                    .accessibilityLabel(L("個人 SDK 權杖"))
                Button(L("透過藍牙配對")) {
                    let token = sdkToken.trimmingCharacters(in: .whitespacesAndNewlines)
                    sdkToken = ""
                    muse.pair(sdkToken: token)
                }
                .buttonStyle(SmallButtonStyle(enabled: canPair))
                .fixedSize().disabled(!canPair)
            }
            pairingGuide
        }
    }

    private var pairingGuide: some View {
        detail(L("請在可信任的環境中配對，並留在此頁。在手機的 Muse 開啟 Settings → Devices → Developer mode → Allow community devices，再選 Add Device。"))
    }

    @ViewBuilder private var pairing: some View {
        HStack(spacing: 8) {
            Text(L("正在配對")).font(Theme.ui(13, .semibold))
            deviceName
            Spacer(minLength: 0)
            if !muse.approvalPending {
                Button(L("取消配對")) { muse.cancelPairing() }
                    .buttonStyle(SmallButtonStyle()).fixedSize()
            }
        }
        if muse.approvalPending {
            VStack(alignment: .leading, spacing: 8) {
                Text(L("確認你的手機正在配對，才允許透過藍牙傳送 SDK 權杖。"))
                    .font(Theme.ui(13, .semibold)).foregroundColor(Theme.tx)
                    .fixedSize(horizontal: false, vertical: true)
                detail(L("請在 60 秒內確認。若不是你發起的配對，請拒絕。"))
                HStack(spacing: 10) {
                    Button(L("拒絕")) { muse.approvePairing(false) }
                    Button(L("允許傳送權杖")) { muse.approvePairing(true) }
                }
                .buttonStyle(SmallButtonStyle())
            }
            .frame(maxWidth: .infinity, alignment: .leading)
            .padding(10)
            .background(RoundedRectangle(cornerRadius: 6).fill(Theme.well))
            .overlay(RoundedRectangle(cornerRadius: 6).strokeBorder(Theme.tx))
        } else {
            pairingGuide
            detail(L("在手機上開啟裝置搜尋頁後，請至少等 5 秒，再選取上方裝置並確認配對。若詢問 Wi-Fi，請選 Use current connection。"))
        }
    }

    private var deviceName: some View {
        Text(verbatim: muse.deviceName).font(Theme.mono(12)).foregroundColor(Theme.secondary)
            .lineLimit(1).minimumScaleFactor(0.8).truncationMode(.middle).help(muse.deviceName)
    }

    private var pairedDevice: some View {
        HStack(spacing: 8) {
            Circle().fill(Theme.rx).frame(width: 7, height: 7)
            Text(L("已配對")).font(Theme.ui(12, .semibold)).fixedSize()
            deviceName
            Spacer(minLength: 0)
            Button(L("解除配對")) { confirmUnpair = true }
                .buttonStyle(SmallButtonStyle()).fixedSize()
        }
    }

    @ViewBuilder private var notificationSettings: some View {
        CheckBox(isOn: $muse.enabled, title: L("收到新圖時通知 Muse"))
        detail(L("重啟後會沿用通知設定。傳送圖片或呼號到 Muse 雲端須每次另行勾選。圖片可能含個資。"))
        Rectangle().fill(Theme.separator).frame(height: 1)
        CheckBox(isOn: $muse.shareImages, title: L("附上收到的圖片"))
        CheckBox(isOn: $muse.includeCallsign, title: L("附上對方呼號"))
        CheckBox(isOn: $muse.includeSignal, title: L("附上模式與訊雜比（SNR）"))
        CheckBox(isOn: $muse.waitForHQ, title: L("HQ 模式等收到最終畫面再通知"))
        HStack(spacing: 12) {
            Text(L("最短通知間隔"))
            Spacer(minLength: 0)
            SegmentedControl(options: [(0, L("不限")), (10, L("%d 秒", 10)), (30, L("%d 秒", 30)),
                                       (60, L("%d 分鐘", 1)), (300, L("%d 分鐘", 5))],
                             selection: $muse.interval, horizontalPadding: 8, fillWidth: false)
                .accessibilityLabel(L("最短通知間隔"))
        }
        if muse.interval == 0 {
            detail(L("每張圖都會通知，連續收圖可能很快用完 Muse 額度。"), color: Theme.tx)
        } else {
            detail(L("第一張立即通知。間隔內合併回報張數，若允許附圖，只附最新一張。"))
        }
        if muse.enabled {
            HStack(spacing: 10) {
                Button(L("傳送 TEST 到 Muse")) { muse.sendTest() }
                    .buttonStyle(SmallButtonStyle(enabled: !muse.busy)).disabled(muse.busy).fixedSize()
                Button(L("更換通知對話")) { confirmChatChange = true }
                    .buttonStyle(SmallButtonStyle(enabled: !muse.busy)).disabled(muse.busy)
            }
            detail(L("會傳送實際通知，不會從電台發射。"))
        }
    }
}

private struct MuseTermsView: View {
    @ObservedObject var muse: MuseNotifier
    @Environment(\.dismiss) private var dismiss

    var body: some View {
        VStack(alignment: .leading, spacing: 16) {
            Text(L("Muse 條款與資料使用說明"))
                .font(Theme.ui(16, .semibold)).accessibilityAddTraits(.isHeader)
            ViewThatFits(in: .vertical) {
                information.fixedSize(horizontal: false, vertical: true)
                ScrollView { information }
            }
            .frame(maxHeight: 410)
            Rectangle().fill(Theme.separator).frame(height: 1)
            HStack(spacing: 10) {
                Spacer(minLength: 0)
                Button(muse.hasAcceptedTerms ? L("關閉") : L("取消")) { dismiss() }
                    .buttonStyle(SmallButtonStyle())
                    .keyboardShortcut(.cancelAction)
                if !muse.hasAcceptedTerms {
                    Button {
                        muse.acceptTerms()
                        dismiss()
                    } label: {
                        Text(L("同意條款並繼續"))
                            .font(Theme.ui(13, .semibold)).foregroundColor(Theme.well)
                            .padding(.horizontal, 12).frame(height: 28)
                            .background(RoundedRectangle(cornerRadius: 6).fill(Theme.rx))
                    }
                    .buttonStyle(.plain)
                }
            }
        }
        .padding(20)
        .frame(width: 504)
        .font(Theme.ui(13)).foregroundColor(Theme.text)
        .background(Theme.panel)
        .environment(\.colorScheme, .dark)
    }

    private var information: some View {
        VStack(alignment: .leading, spacing: 14) {
            section(L("個人使用與權杖"),
                    L("NBeeTV 提供第三方整合，使用時須遵守 Muse 服務與 SDK 權杖條款。僅限個人非商業用途。請用自己的 Muse 帳號申請權杖，切勿分享。每枚權杖最多連結 50 台裝置。"))
            Link(L("閱讀 Muse SDK 權杖條款"), destination: URL(string: "https://gadgets.muse.ai/sdk-terms")!)
                .foregroundColor(Theme.rx)
            section(L("配對與儲存"),
                    L("經你確認後，NBeeTV 會透過藍牙將 SDK 權杖傳到手機，並將權杖與裝置憑證存入這台 Mac 的鑰匙圈。NBeeTV 會透過網路向 Muse 驗證及更新憑證。"))
            section(L("傳送到 Muse 的資料"),
                    L("啟用通知後，即時收到新圖或手動傳送 TEST 時，NBeeTV 會直接通知 Muse 雲端，可能消耗額度。閒置時不輪詢。收圖通知預設包含張數、模式與訊雜比（SNR）。可另附呼號或圖片，圖片可能含個資。"))
            section(L("停止通知"),
                    L("你可以隨時停用通知，或解除本機配對以刪除鑰匙圈中的配對資料。這些操作無法撤回已送達 Muse 的資料。"))
        }
        .frame(maxWidth: .infinity, alignment: .leading)
    }

    private func section(_ title: String, _ text: String) -> some View {
        VStack(alignment: .leading, spacing: 4) {
            Text(title).font(Theme.ui(13, .semibold)).accessibilityAddTraits(.isHeader)
            Text(text).foregroundColor(Theme.secondary).fixedSize(horizontal: false, vertical: true)
        }
    }
}
