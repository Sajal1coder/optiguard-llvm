import os
import lit.formats

config.name = "OptiGuard"
config.test_format = lit.formats.ShTest(execute_external=False)
config.suffixes = [".ll"]

# Allow running directly from source tree with lit -D... params if needed.
if not hasattr(config, "test_source_root") or not config.test_source_root:
    config.test_source_root = os.path.dirname(__file__)

opt_bin = getattr(config, "opt_bin", "opt")
filecheck_bin = getattr(config, "filecheck_bin", "FileCheck")
plugin_path = lit_config.params.get(
    "plugin_path", getattr(config, "optiguard_plugin", "")
)
runtime_path = lit_config.params.get(
    "runtime_path", getattr(config, "optiguard_runtime", "")
)

# Register substitutions used in RUN lines across *.ll tests.
config.substitutions.append(("%opt", opt_bin))
config.substitutions.append(("%FileCheck", filecheck_bin))
config.substitutions.append(("%plugin", plugin_path))
config.substitutions.append(("%runtime", runtime_path))
