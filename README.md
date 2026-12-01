## Portal 2: Actual Community Edition - Source tree

Building instructions (currently only Windows is supported):
1. Install Visual Studio 2026 (with C++ desktop development workload)
2. Clone this repository and run `build_portal2_win64.bat` (or `build_portal2.bat` if you want the 32-bit version)

   Make sure you have Git LFS installed and enabled, as library files are stored in LFS.
3. Open the `portal2_win64.slnx` (or `portal2.slnx` if you chose to run `build_portal2.bat`) solution in Visual Studio.
4. Build the solution (Release is recommended for performance).
