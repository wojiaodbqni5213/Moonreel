// Moonreel iOS — 导入用文档选择器（UIKit UIDocumentPickerViewController 包装）
// 说明：SwiftUI `.fileImporter` 在 LiveContainer/SideStore 等虚拟化容器里可能不回调或卡住；
//       这里直接用 UIKit 选择器，并对压缩包/文件夹统一使用 asCopy=true，让系统把所选项目复制进
//       App 自己的临时目录，后续导入只读本地副本，不再依赖跨容器 security-scoped 访问。
import SwiftUI
import UIKit
import UniformTypeIdentifiers

struct ImportDocumentPicker: UIViewControllerRepresentable {
    let contentTypes: [UTType]
    let allowsMultipleSelection: Bool
    let asCopy: Bool
    let onPick: ([URL]) -> Void
    let onCancel: () -> Void

    func makeCoordinator() -> Coordinator { Coordinator(self) }

    func makeUIViewController(context: Context) -> UIDocumentPickerViewController {
        let picker = UIDocumentPickerViewController(forOpeningContentTypes: contentTypes, asCopy: asCopy)
        picker.allowsMultipleSelection = allowsMultipleSelection
        picker.delegate = context.coordinator
        return picker
    }

    func updateUIViewController(_ uiViewController: UIDocumentPickerViewController, context: Context) {}

    final class Coordinator: NSObject, UIDocumentPickerDelegate {
        private let parent: ImportDocumentPicker
        init(_ parent: ImportDocumentPicker) { self.parent = parent }

        func documentPicker(_ controller: UIDocumentPickerViewController, didPickDocumentsAt urls: [URL]) {
            parent.onPick(urls)
        }

        func documentPickerWasCancelled(_ controller: UIDocumentPickerViewController) {
            parent.onCancel()
        }
    }
}
