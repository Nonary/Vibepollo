"""Exercise the bootstrapper's payload selection and handoff with inert OS doubles."""
import pathlib
import re
import subprocess
import sys
import tempfile

source = (pathlib.Path(__file__).resolve().parents[1] / "VibeshineInstaller.cs").read_text(encoding="utf-8")
methods = []
for name in ("ResolveMsiPath", "VerifyMsiPayloadTrust", "ValidateResolvedMsiPayload",
             "RevalidateResolvedMsiPayload", "RunMsiexec"):
    methods.append(re.search(r"(?ms)^    private static [^\r\n]+\b" + name + r"\(.*?^    \}", source).group())

fixture = r"""
using System;
using System.Collections.Generic;
using System.IO;
using System.Linq;

internal static class PayloadRegression {
    private static bool hasEmbedded, extractFails, elevated, trusted, validPackage = true;
    private static bool hashMatches = true;
    private static int sidecarProbes, copies, launches;
    private static Lazy<bool> RequireSignedMsiPayload = new Lazy<bool>(() => true);
    private static readonly Lazy<string> SecureEmbeddedMsiDirectory = new Lazy<string>(() => "protected");
    private static readonly System.Collections.Concurrent.ConcurrentDictionary<string, string> ResolvedMsiPayloadHashes =
      new System.Collections.Concurrent.ConcurrentDictionary<string, string>(StringComparer.OrdinalIgnoreCase);
    private static class Assembly {
      public static AssemblyFixture GetExecutingAssembly() => new AssemblyFixture();
    }
    private sealed class AssemblyFixture {
      public string[] GetManifestResourceNames() => hasEmbedded ? new[] {"Payload.msi"} : Array.Empty<string>();
    }
    private static class File {
      public static bool Exists(string path) => true;
      public static void Copy(string from, string to) { ++copies; }
    }
    private static class Directory {
      public static void CreateDirectory(string path) {}
    }
    private sealed class Package {
      public string ProductCode => "valid-product";
    }
    private static string FindSidecarMsi() { ++sidecarProbes; return "neighbor.msi"; }
    private static string ExtractEmbeddedMsi(bool fresh) {
      if (extractFails) throw new IOException("extraction failed");
      ResolvedMsiPayloadHashes["embedded.msi"] = "embedded hash";
      return "embedded.msi";
    }
    private static bool IsProcessElevated() => elevated;
    private static bool VerifyAuthenticodeSignature(string path) => trusted;
    private static bool FileHashMatches(string path, string hash) => hashMatches;
    private static Package TryGetPayloadMsiInfo(string path) => validPackage ? new Package() : null;
    private static bool LooksLikeProductCode(string value) => value == "valid-product";
    private static string GetMsiPathArgument(List<string> args) => args[0] == "/i" ? args[1] : null;
    private static string TryGetMsiLogPath(List<string> args) => "";
    private static string ResolveMsiexecPath() => "msiexec";
    private static string BuildCommandLine(IReadOnlyList<string> args) => string.Join(" ", args);
    private static void AppendInstallerLogMessage(string path, string message) {}
    private const int MsiExecTimeoutMilliseconds = 1, MsiExecTimeoutExitCode = 1;
    private static int RunProcess(string exe, string args, bool hidden, bool elevate, int timeout, int code, string log) {
      ++launches;
      return 0;
    }

    private static void Check(bool value, string message) {
      if (!value) throw new Exception(message);
    }
    private static void Reject<T>(Action action) where T : Exception {
      try { action(); }
      catch (Exception ex) when (ex is T) { return; }
      throw new Exception("Expected rejection: " + typeof(T).Name);
    }

    public static void Main() {
      hasEmbedded = extractFails = true;
      Reject<IOException>(() => ResolveMsiPath(null));
      Check(sidecarProbes == 0, "extraction failure probed a sidecar");

      extractFails = false;
      Reject<InvalidDataException>(() => ResolveMsiPath(null));
      Check(sidecarProbes == 0 && launches == 0, "signature failure reached fallback or execution");
      trusted = true;
      validPackage = false;
      Reject<InvalidDataException>(() => ResolveMsiPath(null));
      Check(sidecarProbes == 0, "invalid embedded metadata probed a sidecar");

      validPackage = true;
      var embedded = ResolveMsiPath(null);
      hashMatches = false;
      Check(RunMsiexec(new[] {"/i", embedded}, true, false) == 1603 && launches == 0, "changed extraction launched");
      hashMatches = true;
      Check(RunMsiexec(new[] {"/i", embedded}, true, false) == 0 && launches == 1, "valid embedded MSI was not handed off");

      hasEmbedded = false;
      elevated = true;
      trusted = false;
      Reject<InvalidDataException>(() => ResolveMsiPath(null));
      trusted = true;
      var sidecar = ResolveMsiPath(null);
      Check(sidecar.StartsWith("protected") && sidecarProbes == 2 && copies == 2, "sidecar was not staged");
      trusted = false;
      Check(RunMsiexec(new[] {"/i", sidecar}, true, false) == 1603 && launches == 1, "untrusted staged MSI launched");

      RequireSignedMsiPayload = new Lazy<bool>(() => false);
      Check(ResolveMsiPath(null) == "neighbor.msi", "unsigned development sidecar was rejected");
    }
@METHODS@
}
"""

with tempfile.TemporaryDirectory(prefix="msi-payload-test-") as directory:
    root = pathlib.Path(directory)
    project = root / "Test.csproj"
    project.write_text('<Project Sdk="Microsoft.NET.Sdk"><PropertyGroup><OutputType>Exe</OutputType>'
                       '<TargetFramework>net8.0</TargetFramework></PropertyGroup></Project>', encoding="utf-8")
    (root / "NuGet.Config").write_text('<configuration><packageSources><clear /></packageSources></configuration>',
                                     encoding="utf-8")
    (root / "Program.cs").write_text(fixture.replace("@METHODS@", "\n".join(methods)), encoding="utf-8")
    subprocess.run([sys.argv[1], "run", "--project", str(project)], cwd=root, check=True)
