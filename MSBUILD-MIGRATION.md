# Native MSBuild build

## Status

The native MSBuild migration is complete for the supported Windows Release build and test workflow. Premake is no longer part of the build path.

- `Ultimate-ASI-Loader.sln` is the root solution.
- `build/*.vcxproj` contains the production, plugin, test-runner and fixture projects.
- `Directory.Build.props` and `build/CommonSettings.props` hold shared compiler, linker, output and resource-version settings.
- `.github/workflows/msbuild.yml` builds Win32 and x64, runs the test suites and packages the release artifacts.
- `appveyor.yml` uses the same solution and test executables; it no longer invokes a project generator.

## CI verification

GitHub Actions run [48407345294](https://github.com/maartix1/Ultimate-ASI-Loader/actions/runs/48407345294) completed successfully for commit `0926b40066ffd1ade6bb6a1d7c2f0308c88ca422`.

The run passed:
- MSBuild Release solution builds for Win32 and x64.
- Unit tests for Win32 and x64.
- Win32 window-mode compatibility tests.
- C++ snippet-engine tests for Win32 and x64.
- x64 integration tests, including the proxy/host and protection-stub fixture matrix.
- Packaging and artifact upload.

Debug configurations are present in the solution but are not part of this CI run. AppVeyor's updated native configuration still needs its own hosted run to verify service-specific environment settings.

## Version resources

MSBuild defaults to version `8.0.0.0` for local builds. CI passes numeric version components and the commit SHA to the resource compiler, so the file/product version strings and Git hash in the version resource track the build instead of remaining hard-coded.

## Dependencies

The `external/*` Git submodules are still required source dependencies (for example injector, miniz, vorbis and d3d8to9); they are not build-system leftovers and must remain.
