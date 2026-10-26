// SPDX-License-Identifier: MPL-2.0
import Foundation

@main struct FileSelectionTests {
  @MainActor static func main() {
    let first = URL(fileURLWithPath: "/tmp/first recording.ts")
    let second = URL(fileURLWithPath: "/tmp/second.m2ts")
    var starts: [URL] = []
    var stops: [URL] = []
    let selection = SampleFileSelection { url in
      SecurityScopedPlaybackFile(
        url: url,
        startAccessing: {
          starts.append($0)
          return true
        },
        stopAccessing: { stops.append($0) })
    }

    precondition(selection.text.isEmpty && selection.selectedFile == nil)
    selection.select(first)
    precondition(selection.text == first.path)
    precondition(selection.selectedFile?.url == first)
    precondition(starts == [first] && stops.isEmpty)

    var active = selection.selectedFile
    selection.select(second)
    precondition(selection.text == second.path)
    precondition(active?.url == first)
    precondition(starts == [first, second] && stops.isEmpty)
    active = nil
    precondition(stops == [first])

    active = selection.selectedFile
    selection.text = "https://example.invalid/recording.ts"
    precondition(selection.selectedFile == nil)
    precondition(active?.url == second && stops == [first])
    active = nil
    precondition(stops == [first, second])

    selection.select(first)
    active = selection.selectedFile
    active = nil
    precondition(selection.selectedFile?.url == first)
    precondition(starts == [first, second, first] && stops == [first, second])
    selection.text = first.path
    precondition(selection.selectedFile?.url == first)
    selection.text = ""
    precondition(stops == [first, second, first])

    var unscoped: SecurityScopedPlaybackFile? = SecurityScopedPlaybackFile(
      url: first, startAccessing: { _ in false },
      stopAccessing: { _ in preconditionFailure("Unacquired scope must not be stopped") })
    precondition(unscoped?.url == first)
    unscoped = nil
    print("PASS selection and access lifetime")
  }
}
