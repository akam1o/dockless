// linux/amd64 images, their programs run by FEX-Emu: a bundle of it (bin/FEX and bin/FEXServer, linked against
// /.dockless/fex/lib; lib/ with their aarch64 libraries; share/fex-emu) the engine shows at /.dockless/fex
// (its --fex), in $DOCKLESS_FEX_BUNDLE or ~/.dockless/fex
import Foundation

public enum Fex {
    static var bundle: String? {
        let dir = ProcessInfo.processInfo.environment["DOCKLESS_FEX_BUNDLE"] ?? "\(Store.home)/fex"
        return FileManager.default.isExecutableFile(atPath: "\(dir)/bin/FEX") ? dir : nil
    }
}
