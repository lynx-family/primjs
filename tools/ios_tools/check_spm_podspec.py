#!/usr/bin/env python3
# Copyright 2026 The Lynx Authors. All rights reserved.
# Licensed under the Apache License Version 2.0 that can be found in the
# LICENSE file in the root directory of this source tree.
"""Checks that the Swift package builds the same thing as PrimJS.podspec.

Compares the podspec, as CocoaPods evaluates it, with the manifest, as SwiftPM
evaluates it: compiled sources, public headers with their include paths,
preprocessor definitions (with and without the Debugger trait), linked
libraries and frameworks, and the C++ standard.

A subspec or podspec attribute this script does not know is an error rather
than being skipped, so new podspec features cannot go unnoticed.

Not compared: header search paths (a missing one fails the build) and
compiler_flags (SwiftPM does not allow them in a package others depend on).

Usage (needs `pod` and `swift` on PATH):
  bundle exec python3 tools/ios_tools/check_spm_podspec.py
"""

import json
import re
import shlex
import shutil
import subprocess
import sys

from generate_spm_headers import ROOT, Headers, collect_mappings, mapped_path

# SwiftPM target -> podspec subspecs. Same mapping as in Package.swift.
SUBSPECS = {
    "PrimJS": ("quickjs", "quickjs_debugger", "log", "umbrella"),
    "PrimJSNAPI": ("napi/core", "napi/env", "napi/quickjs"),
    "PrimJSNAPIJSC": ("napi/jsc",),
    "PrimJSNAPIAdapter": ("napi/adapter",),
}
# The subspec whose definitions only apply with the trait.
DEBUGGER_TRAIT = "Debugger"
DEBUGGER_SUBSPEC = "quickjs_debugger"
# The target that carries the settings of the podspec root.
ROOT_TARGET = "PrimJS"

SOURCE_SUFFIXES = (".c", ".cc", ".cpp", ".m", ".mm", ".s", ".S")

FILE_ATTRIBUTES = {
    "source_files", "public_header_files", "private_header_files",
    "exclude_files", "header_dir", "header_mappings_dir",
}
KNOWN_ATTRIBUTES = FILE_ATTRIBUTES | {
    "name", "subspecs", "dependencies", "pod_target_xcconfig", "libraries",
    "frameworks",
}
# Metadata, and settings without a SwiftPM counterpart. The module map is
# hand-written for SwiftPM and covered by the Swift test.
IGNORED_ROOT_ATTRIBUTES = {
    "version", "summary", "description", "homepage", "license", "authors",
    "source", "platforms", "default_subspecs", "compiler_flags", "module_map",
}
KNOWN_XCCONFIG = {
    "GCC_PREPROCESSOR_DEFINITIONS", "CLANG_CXX_LANGUAGE_STANDARD",
    "HEADER_SEARCH_PATHS",
}


def run_json(*command):
    if not shutil.which(command[0]):
        sys.exit(f"error: `{command[0]}` is not on PATH")
    result = subprocess.run(command, cwd=ROOT, stdout=subprocess.PIPE,
                            stderr=subprocess.PIPE, encoding="utf-8")
    if result.returncode:
        sys.exit(f"error: `{' '.join(command)}` failed\n"
                 f"{result.stdout}{result.stderr}")
    return json.loads(result.stdout)


def as_list(value):
    if value is None:
        return []
    return value if isinstance(value, list) else [value]


def parse_defines(definitions):
    """["A", "B=0"] -> {"A": "1", "B": "0"}; -DA means -DA=1."""
    pairs = (d.partition("=") for d in definitions)
    return {name: value if eq else "1" for name, eq, value in pairs}


def expand_braces(pattern):
    match = re.search(r"\{([^{}]*)\}", pattern)
    if not match:
        return [pattern]
    head, tail = pattern[:match.start()], pattern[match.end():]
    return [expanded for option in match[1].split(",")
            for expanded in expand_braces(head + option + tail)]


class Podspec:
    """PrimJS.podspec with its subspecs keyed by path, e.g. "napi/core"."""

    def __init__(self, root):
        self.root = root
        self.name = root["name"]
        self.subspecs = {}
        self._collect(root, "")

    def _collect(self, spec, prefix):
        for child in spec.get("subspecs", []):
            path = prefix + child["name"]
            self.subspecs[path] = child
            self._collect(child, path + "/")

    def files(self, path, attribute):
        return {file for pattern in as_list(self.subspecs[path].get(attribute))
                for expanded in expand_braces(pattern)
                for file in ROOT.glob(expanded) if file.is_file()}

    def sources(self, path):
        return self.files(path, "source_files") - self.files(
            path, "exclude_files")

    def public_headers(self, path):
        """Returns {include path: header}, like Headers/Public/PrimJS."""
        attribute = ("public_header_files"
                     if "public_header_files" in self.subspecs[path]
                     else "source_files")
        headers = (self.files(path, attribute)
                   - self.files(path, "exclude_files")
                   - self.files(path, "private_header_files"))
        group = Headers(
            patterns=(),
            header_dir=self.subspecs[path].get("header_dir"),
            mappings_dir=self.subspecs[path].get("header_mappings_dir"))
        return {mapped_path(group, header).as_posix(): header
                for header in headers if header.suffix == ".h"}

    def with_dependencies(self, paths):
        """The subspecs and everything they depend on, dependencies first."""
        ordered = []

        def visit(path):
            for dependency in self.subspecs[path].get("dependencies", {}):
                visit(dependency[len(self.name) + 1:])
            if path not in ordered:
                ordered.append(path)

        for path in paths:
            visit(path)
        return ordered

    def defines(self, paths):
        """Definitions of the root and the subspecs; later ones win."""
        specs = [self.root]
        for path in paths:
            parts = path.split("/")
            specs += [self.subspecs["/".join(parts[:i + 1])]
                      for i in range(len(parts))]
        result = {}
        for spec in specs:
            xcconfig = spec.get("pod_target_xcconfig", {})
            value = xcconfig.get("GCC_PREPROCESSOR_DEFINITIONS", "")
            result.update(parse_defines(shlex.split(value)))
        return result


class Package:
    """Package.swift as evaluated by SwiftPM."""

    def __init__(self, manifest, description):
        self.cxx_standard = manifest["cxxLanguageStandard"]
        self.targets = {t["name"]: t for t in manifest["targets"]
                        if t["type"] != "test"}
        self.sources = {t["name"]: {ROOT / t["path"] / s for s in t["sources"]}
                        for t in description["targets"]}

    def settings(self, target, kind, traits=()):
        """Values of the settings of one kind that apply with these traits."""
        for setting in self.targets[target]["settings"]:
            required = setting.get("condition", {}).get("traits")
            if kind in setting["kind"] and (
                    not required or set(required) & set(traits)):
                yield setting["kind"][kind]["_0"]

    def with_dependencies(self, target):
        """The target and its unconditional dependencies, those first."""
        result = []
        for dependency in self.targets[target]["dependencies"]:
            (name, condition), = dependency.values()
            if not condition:
                result += self.with_dependencies(name)
        return result + [target]


def relative(path):
    return path.relative_to(ROOT).as_posix()


def diff(what, pod, spm):
    """Compares two dicts or two sets."""
    pod, spm = (x if isinstance(x, dict) else dict.fromkeys(x, "")
                for x in (pod, spm))
    for key in sorted(pod.keys() - spm.keys()):
        yield f"{what}: {key} is only in the podspec"
    for key in sorted(spm.keys() - pod.keys()):
        yield f"{what}: {key} is only in the Swift package"
    for key in sorted(pod.keys() & spm.keys()):
        if pod[key] != spm[key]:
            yield (f"{what}: {key} is {pod[key]} in the podspec and "
                   f"{spm[key]} in the Swift package")


def check_coverage(podspec, package):
    """Everything in the podspec is something this script understands."""
    yield from diff("targets", SUBSPECS.keys(), package.targets.keys())

    mapped = {path for paths in SUBSPECS.values() for path in paths}
    for path in sorted(mapped - podspec.subspecs.keys()):
        yield f"subspec {path}: mapped in SUBSPECS but not in the podspec"

    specs = {"root": podspec.root, **podspec.subspecs}
    for path, spec in specs.items():
        known = KNOWN_ATTRIBUTES
        if path == "root":
            known = known | IGNORED_ROOT_ATTRIBUTES
        for attribute in sorted(spec.keys() - known):
            yield f"{path}: podspec attribute {attribute} is not supported"
        for key in sorted(spec.get("pod_target_xcconfig", {}).keys()
                          - KNOWN_XCCONFIG):
            yield f"{path}: xcconfig setting {key} is not supported"
        for dependency in spec.get("dependencies", {}):
            if not dependency.startswith(podspec.name + "/"):
                yield f"{path}: external dependency {dependency}"
        # Subspecs that only group or alias others have nothing to map.
        content = spec.keys() & (FILE_ATTRIBUTES | {"libraries", "frameworks"})
        if path == "root":
            content &= FILE_ATTRIBUTES
        if content and path not in mapped:
            yield f"subspec {path}: not mapped to a SwiftPM target"
        if content and spec.get("subspecs"):
            yield f"{path}: files next to nested subspecs are not supported"


def check_sources(podspec, package):
    for target, paths in SUBSPECS.items():
        pod = {relative(file) for path in paths
               for file in podspec.sources(path)
               if file.suffix in SOURCE_SUFFIXES}
        spm = {relative(file) for file in package.sources[target]
               if file.suffix in SOURCE_SUFFIXES}
        yield from diff(f"{target} source", pod, spm)


def check_headers(podspec):
    pod = {f"{target}/{include}": relative(header)
           for target, paths in SUBSPECS.items() for path in paths
           for include, header in podspec.public_headers(path).items()}
    spm = {key: relative(header) for key, header in collect_mappings().items()}
    yield from diff("public header (see TARGETS in generate_spm_headers.py)",
                    pod, spm)


def check_defines(podspec, package):
    for traits in ((), (DEBUGGER_TRAIT,)):
        subspecs = {target: [path for path in paths
                             if traits or path != DEBUGGER_SUBSPEC]
                    for target, paths in SUBSPECS.items()}
        for target, own in subspecs.items():
            # The pod is a single target, so a subspec's definitions apply to
            # everything it is built with. Its own win over inherited ones.
            paths = podspec.with_dependencies(
                [path for dependency in package.with_dependencies(target)
                 for path in subspecs[dependency]])
            pod = podspec.defines(paths + own)
            spm = parse_defines(package.settings(target, "define", traits))
            label = f"{target} define"
            if traits:
                label += f" with the {DEBUGGER_TRAIT} trait"
            yield from diff(label, pod, spm)


def check_linking(podspec, package):
    for attribute, kind in (("libraries", "linkedLibrary"),
                            ("frameworks", "linkedFramework")):
        for target, paths in SUBSPECS.items():
            specs = [podspec.subspecs[path] for path in paths]
            if target == ROOT_TARGET:
                specs.append(podspec.root)
            pod = {name for spec in specs
                   for name in as_list(spec.get(attribute))}
            yield from diff(f"{target} {attribute}", pod,
                            set(package.settings(target, kind)))


def check_cxx_standard(podspec, package):
    standard = podspec.root.get("pod_target_xcconfig", {}).get(
        "CLANG_CXX_LANGUAGE_STANDARD")
    if standard != package.cxx_standard:
        yield (f"C++ standard: {standard} in the podspec and "
               f"{package.cxx_standard} in the Swift package")


def main():
    podspec = Podspec(run_json("pod", "ipc", "spec", "PrimJS.podspec"))
    package = Package(
        run_json("swift", "package", "dump-package"),
        run_json("swift", "package", "describe", "--type", "json"))

    # The comparisons rely on the mapping being complete.
    problems = list(check_coverage(podspec, package))
    if not problems:
        problems += check_sources(podspec, package)
        problems += check_headers(podspec)
        problems += check_defines(podspec, package)
        problems += check_linking(podspec, package)
        problems += check_cxx_standard(podspec, package)
    if problems:
        print("\n".join(problems), file=sys.stderr)
        sys.exit("The Swift package and PrimJS.podspec differ")
    print("The Swift package matches PrimJS.podspec")


if __name__ == "__main__":
    main()
