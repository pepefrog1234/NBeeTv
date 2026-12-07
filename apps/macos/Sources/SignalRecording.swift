// 48 kHz radio audio only. The shared recorder drains its bounded ring on a writer thread.
import CNBTV
import Foundation

final class SignalRecording {
    let handle = nbtv_signal_create()
    deinit { nbtv_signal_destroy(handle) }

    func push(_ samples: [Float]) {
        samples.withUnsafeBufferPointer { nbtv_signal_push(handle, $0.baseAddress, $0.count) }
    }

    func endStream() { nbtv_signal_end_stream(handle) }
}
