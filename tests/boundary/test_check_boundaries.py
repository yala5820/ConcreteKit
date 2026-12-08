"""Black-box tests for the SDK boundary checker's command-line contract."""

import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

CHECKER = Path(__file__).resolve().parents[2] / "scripts" / "check_boundaries.py"


class BoundaryTests(unittest.TestCase):
    def scan(self, files):
        with tempfile.TemporaryDirectory() as directory:
            for name, contents in files.items():
                path = Path(directory, name)
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_text(contents, encoding="utf-8")
            return subprocess.run(
                [sys.executable, str(CHECKER), "--root", directory],
                capture_output=True, text=True, encoding="utf-8",
            )

    def rejected(self, files, *diagnostics):
        result = self.scan(files)
        self.assertEqual(result.returncode, 1, result.stdout + result.stderr)
        for message in diagnostics:
            self.assertIn(message, result.stderr)
        self.assertEqual(len(result.stderr.splitlines()), len(diagnostics), result.stderr)

    def test_legal_graph_and_lexing(self):
        result = self.scan({
            "contracts/include/concrete/contracts/value.hpp": "#include <optional>\n",
            "runtime/loop/local.hpp": "#include <thread>\n",
            "runtime/loop/run.cpp": (
                '/* #include <jni.h> */\n#include "local.hpp"\n'
                '/* this comment spans lines\n#include <windows.h>\n*/\n'
                'const char* text = R"doc(\n#include <sqlite3.h>\n)doc";\n'
                '// continued comment \\\n#include <llama.h>\n'
                '# /* gap */ include \\\n  <concrete/contracts/value.hpp> // comment\n'
            ),
            "runtime/include/concrete/runtime/core.hpp": "#include <thread>\n",
            "runtime/pipeline/run.cpp": "#include <concrete/runtime/core.hpp>\n",
            "api/app.hpp": "#include <concrete/contracts/value.hpp>\n",
            "modules/tools/foo.cpp": '#include "../../adapters/io.hpp"\n',
            "modules/model/foo.cpp": '#include "../tools/foo.hpp"\n',
            "adapters/io.hpp": "#include <platform/device.h>\n",
            "examples/demo.cpp": "#include <concrete/api/app.hpp>\n",
        })
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_contracts_layer_escapes(self):
        path = "contracts/include/concrete/contracts/value.hpp"
        forbidden = ["runtime", "modules", "adapters", "governance", "api", "examples"]
        headers = [f"<concrete/{layer}/detail.hpp>" for layer in forbidden]
        self.rejected(
            {path: "".join(f"#include {header}\n" for header in headers)},
            *(f"{path}:{n}: [contracts-only] #include {h}" for n, h in enumerate(headers, 1)),
        )

    def test_private_and_unknown_headers(self):
        headers = ["<windows.h>", '"jni.h"', "<pthread.h>", "<curl/curl.h>", "<sqlite3.h>",
                   '"llama.h"', "<onnxruntime_cxx_api.h>", "<nlohmann/json.hpp>",
                   "<boost/asio.hpp>", "<unlisted_vendor/sdk.hpp>", "<sys/mman.h>"]
        path = "contracts/types.hpp"
        self.rejected(
            {path: "".join(f"#include {header}\n" for header in headers)},
            *(f"{path}:{n}: [portable-header] #include {h}" for n, h in enumerate(headers, 1)),
        )

    def test_core_cannot_use_pipeline(self):
        public = "<concrete/runtime/pipeline/info.hpp>"
        self.rejected(
            {
                "runtime/pipeline/include/concrete/runtime/pipeline/info.hpp": "",
                "runtime/loop/run.cpp": (
                    f"// comment\n# include \\\n{public}\n"
                    '#include "../pipeline/include/concrete/runtime/pipeline/info.hpp"\n'
                ),
            },
            f"runtime/loop/run.cpp:2: [runtime-no-pipeline] #include {public}",
            'runtime/loop/run.cpp:4: [runtime-no-pipeline] #include "../pipeline/',
        )

    def test_layer_rules_apply_to_public_headers(self):
        cases = {
            "runtime/include/concrete/runtime/core.hpp": [
                ("<concrete/modules/model/api.h>", "runtime-dependencies"),
                ('"concrete/api/app.hpp"', "runtime-dependencies"),
                ("<cuda.h>", "portable-header"),
            ],
            "runtime/pipeline/include/concrete/runtime/pipeline/info.hpp": [
                ('"concrete/adapters/device.h"', "runtime-dependencies"),
                ("<sqlite3.h>", "portable-header"),
            ],
            "api/app.hpp": [("<concrete/modules/tools/tool.h>", "api-dependencies"),
                            ("<concrete/adapters/device.h>", "api-dependencies")],
            **{f"{layer}/demo.cpp": [("<examples/demo.h>", "no-examples")]
               for layer in ("api", "governance", "adapters", "modules/model")},
        }
        self.rejected(
            {name: "".join(f"#include {h}\n" for h, _ in checks) for name, checks in cases.items()},
            *(f"{name}:{n}: [{rule}] #include {h}" for name, checks in cases.items()
              for n, (h, rule) in enumerate(checks, 1)),
        )

    def test_module_cycle(self):
        self.rejected(
            {
                "modules/a/include/concrete/modules/a/one.hpp": "#include <concrete/modules/b/two.hpp>\n",
                "modules/b/two.hpp": '#include "../c/three.hpp"\n',
                "modules/c/three.hpp": "#include <concrete/modules/a/one.hpp>\n",
            },
            "modules/c/three.hpp:1: [module-cycle] #include <concrete/modules/a/one.hpp>"
            " -- modules/a -> modules/b -> modules/c -> modules/a",
        )

    def test_pipeline_requires_a_public_core_header(self):
        self.rejected(
            {"runtime/loop/local.hpp": "",
             "runtime/pipeline/run.cpp": '#include "../loop/local.hpp"\n'},
            'runtime/pipeline/run.cpp:1: [pipeline-core-interface] #include "../loop/local.hpp"',
        )

    def test_top_level_cycle_across_distinct_modules(self):
        self.rejected(
            {
                "modules/model/read.cpp": '#include "../../adapters/io.hpp"\n',
                "adapters/io.hpp": "#include <concrete/modules/data/buffer.hpp>\n",
            },
            'modules/model/read.cpp:1: [layer-cycle] #include "../../adapters/io.hpp"'
            " -- adapters -> modules -> adapters",
        )

    def test_vendored_private_header(self):
        self.rejected(
            {"contracts/value.hpp": '#include "third_party/engine.hpp"\n',
             "contracts/third_party/engine.hpp": ""},
            'contracts/value.hpp:1: [portable-header] #include "third_party/engine.hpp"',
        )

    def test_macro_operand_is_diagnosed(self):
        self.rejected({"contracts/value.hpp": "#include BACKEND\n"},
                      "contracts/value.hpp:1: [unresolved-include] #include BACKEND")

    def test_multiline_comment_in_directive(self):
        self.rejected(
            {"contracts/include/concrete/contracts/detail": "// note\n# /* two\nlines */ include <jni.h>\n"},
            "contracts/include/concrete/contracts/detail:2: [portable-header] #include <jni.h>",
        )


if __name__ == "__main__":
    unittest.main()
