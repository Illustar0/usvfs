#include <cwchar>
#include <dos_path.h>
#include <gtest/gtest.h>
#include <spdlog/sinks/stdout_sinks.h>
#include <vfs_tree_delta.h>
#include <wildcard.h>
#include <windows_sane.h>

using namespace usvfs::shared;

TEST(WildcardTest, MatchWildcard)
{
  EXPECT_TRUE(wildcard::Match(TEXT("abc"), TEXT("a*")));
  EXPECT_TRUE(wildcard::Match(TEXT("abc"), TEXT("a*c")));
  EXPECT_TRUE(wildcard::Match(TEXT("abc"), TEXT("a?c")));
  EXPECT_TRUE(wildcard::Match(TEXT("abc"), TEXT("abc")));
  EXPECT_TRUE(wildcard::Match(TEXT("abc"), TEXT("abc*")));

  EXPECT_TRUE(wildcard::Match("abc", "*.*"));
  EXPECT_TRUE(wildcard::Match("abc.def", "*"));
  EXPECT_TRUE(wildcard::Match(TEXT("abc"), TEXT("*.*")));
  EXPECT_TRUE(wildcard::Match(TEXT("abc.def"), TEXT("*")));

  EXPECT_NE(nullptr, wildcard::PartialMatch("abc", "*.*"));
  EXPECT_NE(nullptr, wildcard::PartialMatch("abc.def", "*"));
  EXPECT_EQ('\0', *wildcard::PartialMatch("abc", "*.*"));
  EXPECT_EQ('\0', *wildcard::PartialMatch("abc.def", "*"));

  EXPECT_FALSE(wildcard::Match(TEXT("abc"), TEXT("b*")));
}

// the DOS form of the path `path` holds, nothing when it holds none
static std::optional<std::wstring> dosForm(const std::optional<DosPath>& path)
{
  return path ? std::optional(path->str()) : std::nullopt;
}

// more than MAX_PATH characters below the root, in components short enough for NTFS
static std::wstring longRelativePath()
{
  std::wstring path;
  for (wchar_t letter = L'a'; letter < L'g'; ++letter) {
    path += std::wstring(48, letter) + L'\\';
  }
  return path + L"file.txt";
}

TEST(DosPathTest, NormalizesDrivePath)
{
  EXPECT_EQ(LR"(C:\a\b\d)", dosForm(DosPath::fromWin32(LR"(C:/a//b\.\c\..\d. )")));
}

TEST(DosPathTest, DropsTrailingSeparator)
{
  EXPECT_EQ(LR"(C:\a)", dosForm(DosPath::fromWin32(LR"(C:\a\)")));
  EXPECT_EQ(LR"(\\server\share)", dosForm(DosPath::fromWin32(LR"(\\server\share\)")));
  EXPECT_EQ(LR"(C:\a)", dosForm(DosPath::fromNt(LR"(\??\C:\a\\)")));
}

TEST(DosPathTest, KeepsDriveRootSeparator)
{
  EXPECT_EQ(LR"(C:\)", dosForm(DosPath::fromWin32(LR"(C:\)")));
  EXPECT_EQ(LR"(\??\C:\)", DosPath::fromNt(LR"(\??\C:\\)")->ntPath());
}

TEST(DosPathTest, NormalizesUncPath)
{
  EXPECT_EQ(LR"(\\server\share\y)",
            dosForm(DosPath::fromWin32(LR"(\\server\share\x\..\y)")));
}

TEST(DosPathTest, MapsLocalAdministrativeSharesToDrivePaths)
{
  const auto root = DosPath::fromWin32(LR"(\\localhost\C$)");
  ASSERT_TRUE(root);
  EXPECT_EQ(LR"(C:\)", root->localDrivePath().str());

  const auto directory = DosPath::fromWin32(LR"(\\127.0.0.1\c$\dir)");
  ASSERT_TRUE(directory);
  EXPECT_EQ(LR"(c:\dir)", directory->localDrivePath().str());

  const auto mixedCase = DosPath::fromNt(LR"(\??\UNC\LoCaLhOsT\D$\file.txt)");
  ASSERT_TRUE(mixedCase);
  EXPECT_EQ(LR"(D:\file.txt)", mixedCase->localDrivePath().str());
}

TEST(DosPathTest, LeavesDrivePathsAndOtherSharesUnchanged)
{
  for (const auto input : {LR"(C:\dir)", LR"(\\localhost\share)",
                           LR"(\\localhost\C$extra)", LR"(\\otherhost\C$)"}) {
    SCOPED_TRACE(testing::PrintToString(input));
    const auto path = DosPath::fromWin32(input);
    ASSERT_TRUE(path);
    EXPECT_EQ(input, path->localDrivePath().str());
  }
}

TEST(DosPathTest, ClassifiesDriveAndUncPathsAcrossPrefixes)
{
  for (const auto& path :
       {DosPath::fromWin32(LR"(C:\Data)"), DosPath::fromWin32(LR"(\\?\C:\Data)"),
        DosPath::fromNt(LR"(\??\C:\Data)")}) {
    ASSERT_TRUE(path);
    EXPECT_FALSE(path->isUnc()) << path->str();
  }
  for (const auto& path : {DosPath::fromWin32(LR"(\\server\share\Data)"),
                           DosPath::fromWin32(LR"(\\?\UNC\server\share\Data)"),
                           DosPath::fromNt(LR"(\??\UNC\server\share\Data)")}) {
    ASSERT_TRUE(path);
    EXPECT_TRUE(path->isUnc()) << path->str();
  }
}

TEST(DosPathTest, ResolvesRelativePathAgainstCurrentDirectory)
{
  EXPECT_EQ(LR"(C:\Game\Data\plugin.esp)",
            dosForm(DosPath::fromWin32(LR"(Data\..\Data\plugin.esp)", LR"(C:\Game)")));
  EXPECT_EQ(LR"(C:\Game\plugin.esp)",
            dosForm(DosPath::fromWin32(L"plugin.esp", LR"(C:\Game\)")));
}

TEST(DosPathTest, ResolvesRootedPathAgainstCurrentDirectoryRoot)
{
  EXPECT_EQ(LR"(D:\Windows)",
            dosForm(DosPath::fromWin32(LR"(\Windows)", LR"(D:\Game)")));
  EXPECT_EQ(LR"(\\server\share\x)",
            dosForm(DosPath::fromWin32(LR"(\x)", LR"(\\server\share\dir)")));
}

TEST(DosPathTest, ResolvesDriveRelativePathAgainstCurrentDirectoryOnItsDrive)
{
  EXPECT_EQ(LR"(D:\Game\Data)", dosForm(DosPath::fromWin32(L"d:Data", LR"(D:\Game)")));
  EXPECT_EQ(LR"(D:\Game)", dosForm(DosPath::fromWin32(L"D:", LR"(D:\Game)")));
}

TEST(DosPathTest, ResolvesDriveRelativePathOnAnotherDriveWithoutCurrentDirectory)
{
  const auto path = dosForm(DosPath::fromWin32(L"E:Data", LR"(D:\Game)"));

  ASSERT_TRUE(path);
  EXPECT_TRUE(path->starts_with(LR"(E:\)")) << *path;
  EXPECT_TRUE(path->ends_with(LR"(\Data)")) << *path;
}

TEST(DosPathTest, ResolvesRelativePathAgainstProcessCurrentDirectory)
{
  wchar_t expected[MAX_PATH];
  ASSERT_NE(0UL, ::GetFullPathNameW(L"plugin.esp", MAX_PATH, expected, nullptr));

  EXPECT_EQ(std::wstring(expected), dosForm(DosPath::fromWin32(L"plugin.esp")));
}

TEST(DosPathTest, TakesVerbatimPathAsItIs)
{
  EXPECT_EQ(LR"(C:\a\..\b)", dosForm(DosPath::fromWin32(LR"(\\?\C:\a\..\b)")));
  EXPECT_EQ(LR"(\\server\share\x)",
            dosForm(DosPath::fromWin32(LR"(\\?\UNC\server\share\x)")));
}

TEST(DosPathTest, TakesNtPathGivenToWin32FunctionAsItIs)
{
  EXPECT_EQ(LR"(C:\a\..\b)",
            dosForm(DosPath::fromWin32(LR"(\??\C:\a\..\b)", LR"(D:\Game)")));
}

TEST(DosPathTest, NormalizesLocalDevicePathToDrive)
{
  EXPECT_EQ(LR"(C:\b)", dosForm(DosPath::fromWin32(LR"(\\.\C:\a\..\b)")));
}

TEST(DosPathTest, RejectsWin32PathToNoDriveOrShare)
{
  wchar_t volume[MAX_PATH];
  ASSERT_TRUE(::GetVolumeNameForVolumeMountPointW(LR"(C:\)", volume, MAX_PATH));

  EXPECT_EQ(std::nullopt, dosForm(DosPath::fromWin32(L"")));
  EXPECT_EQ(std::nullopt, dosForm(DosPath::fromWin32(L"", LR"(C:\Game)")));
  EXPECT_EQ(std::nullopt, dosForm(DosPath::fromWin32(LR"(\\.\pipe\name)")));
  EXPECT_EQ(std::nullopt, dosForm(DosPath::fromWin32(L"CON")));
  EXPECT_EQ(std::nullopt, dosForm(DosPath::fromWin32(LR"(\\?\C:)")));
  EXPECT_EQ(std::nullopt, dosForm(DosPath::fromWin32(LR"(\\server)")));
  EXPECT_EQ(std::nullopt,
            dosForm(DosPath::fromWin32(std::wstring(volume) + L"Windows")));
}

TEST(DosPathTest, TakesLongVerbatimPath)
{
  EXPECT_EQ(LR"(C:\)" + longRelativePath(),
            dosForm(DosPath::fromWin32(LR"(\\?\C:\)" + longRelativePath())));
}

TEST(DosPathTest, TakesLongPathWhereFileFunctionsTakeIt)
{
  // a directory the file functions find without the \\?\ prefix only in a process that
  // is long path aware; a rejected path reports a missing parent, as a missing one does
  const std::wstring root =
      LR"(C:\Users\Public\usvfs_dos_path_)" + std::to_wstring(::GetCurrentProcessId());
  std::wstring directory = root;
  ::CreateDirectoryW(root.c_str(), nullptr);
  for (wchar_t letter = L'a'; letter < L'g'; ++letter) {
    directory += L'\\' + std::wstring(48, letter);
    ::CreateDirectoryW((LR"(\\?\)" + directory).c_str(), nullptr);
  }
  const bool isCreated =
      ::GetFileAttributesW((LR"(\\?\)" + directory).c_str()) != INVALID_FILE_ATTRIBUTES;
  const bool isTaken =
      ::GetFileAttributesW(directory.c_str()) != INVALID_FILE_ATTRIBUTES;
  const bool isConverted = DosPath::fromWin32(directory).has_value();
  for (; directory.size() > root.size(); directory.erase(directory.rfind(L'\\'))) {
    ::RemoveDirectoryW((LR"(\\?\)" + directory).c_str());
  }
  ::RemoveDirectoryW((LR"(\\?\)" + root).c_str());

  ASSERT_TRUE(isCreated);
  EXPECT_EQ(isTaken, isConverted);
}

TEST(DosPathTest, NormalizesLongFullPathInAnyProcess)
{
  const std::wstring path = LR"(C:/)" + longRelativePath() + LR"(\.\sub\..\name. )";

  EXPECT_EQ(LR"(C:\)" + longRelativePath() + LR"(\name)",
            dosForm(DosPath::fromFullPath(path)));
}

TEST(DosPathTest, TakesFullPathOnShare)
{
  EXPECT_EQ(LR"(\\server\share\x)",
            dosForm(DosPath::fromFullPath(LR"(\\server\share\x)")));
}

TEST(DosPathTest, TakesVerbatimFullPath)
{
  EXPECT_EQ(LR"(C:\x)", dosForm(DosPath::fromFullPath(LR"(\\?\C:\x)")));
}

TEST(DosPathTest, RejectsFullPathToNoDriveOrShare)
{
  EXPECT_EQ(std::nullopt, dosForm(DosPath::fromFullPath(LR"(\\.\pipe\name)")));
  EXPECT_EQ(std::nullopt, dosForm(DosPath::fromFullPath(LR"(\\server)")));
}

TEST(DosPathTest, TakesNtPathInDosDeviceNamespace)
{
  EXPECT_EQ(LR"(C:\a\..\b)", dosForm(DosPath::fromNt(LR"(\??\C:\a\..\b)")));
  EXPECT_EQ(LR"(\\server\share\dir)",
            dosForm(DosPath::fromNt(LR"(\??\UNC\server\share\dir)")));
  EXPECT_EQ(LR"(\\server\share)", dosForm(DosPath::fromNt(LR"(\??\unc\server\share)")));
}

TEST(DosPathTest, RejectsNtPathToNoDriveOrShare)
{
  EXPECT_EQ(std::nullopt, dosForm(DosPath::fromNt(L"")));
  // a name relative to a directory handle the hooks do not track
  EXPECT_EQ(std::nullopt, dosForm(DosPath::fromNt(L"x")));
  EXPECT_EQ(std::nullopt, dosForm(DosPath::fromNt(LR"(dir\file)")));
  EXPECT_EQ(std::nullopt, dosForm(DosPath::fromNt(LR"(\Device\HarddiskVolume1\dir)")));
  EXPECT_EQ(std::nullopt, dosForm(DosPath::fromNt(LR"(\??\C:)")));
  EXPECT_EQ(std::nullopt, dosForm(DosPath::fromNt(LR"(\??\pipe\name)")));
  EXPECT_EQ(std::nullopt, dosForm(DosPath::fromNt(LR"(\??\UNC\server)")));
  EXPECT_EQ(std::nullopt, dosForm(DosPath::fromNt(LR"(C:\dir)")));
}

TEST(DosPathTest, DeviceRelativePathOmitsTheDriveLetterAndColon)
{
  const auto root = DosPath::fromNt(LR"(\??\C:\)");
  ASSERT_TRUE(root);
  EXPECT_EQ(LR"(\)", root->deviceRelativePath());

  const auto file = DosPath::fromNt(LR"(\??\C:\dir\file.txt)");
  ASSERT_TRUE(file);
  EXPECT_EQ(LR"(\dir\file.txt)", file->deviceRelativePath());
}

TEST(DosPathTest, DeviceRelativePathKeepsTheUncServerAndShare)
{
  const auto root = DosPath::fromNt(LR"(\??\UNC\server\share)");
  ASSERT_TRUE(root);
  EXPECT_EQ(LR"(\server\share)", root->deviceRelativePath());

  const auto file = DosPath::fromNt(LR"(\??\UNC\server\share\dir\file.txt)");
  ASSERT_TRUE(file);
  EXPECT_EQ(LR"(\server\share\dir\file.txt)", file->deviceRelativePath());
}

TEST(DosPathTest, ConvertsToNtPath)
{
  EXPECT_EQ(LR"(\??\C:\dir)", DosPath::fromWin32(LR"(C:\dir)")->ntPath());
  EXPECT_EQ(LR"(\??\UNC\server\share\dir)",
            DosPath::fromWin32(LR"(\\server\share\dir)")->ntPath());
}

TEST(DosPathTest, KeepsShortWin32PathAsItIs)
{
  EXPECT_EQ(LR"(C:\dir)", DosPath::fromWin32(LR"(C:\dir)")->win32Path());
  EXPECT_EQ(LR"(\\server\share\dir)",
            DosPath::fromWin32(LR"(\\server\share\dir)")->win32Path());
}

TEST(DosPathTest, PrefixesWin32PathBeyondCreateDirectoryLimit)
{
  // CreateDirectoryW takes the shortest paths: MAX_PATH less room for an 8.3 name
  const std::wstring longest = LR"(C:\)" + std::wstring(MAX_PATH - 12 - 4, L'a');
  const std::wstring tooLong = longest + L"a";

  EXPECT_EQ(longest, DosPath::fromWin32(longest)->win32Path());
  EXPECT_EQ(LR"(\\?\)" + tooLong, DosPath::fromWin32(tooLong)->win32Path());
}

TEST(DosPathTest, PrefixesLongWin32Path)
{
  const std::wstring longPath = longRelativePath();

  EXPECT_EQ(LR"(\\?\C:\)" + longPath,
            DosPath::fromFullPath(LR"(C:\)" + longPath)->win32Path());
  EXPECT_EQ(LR"(\\?\UNC\server\share\)" + longPath,
            DosPath::fromFullPath(LR"(\\server\share\)" + longPath)->win32Path());
}

TEST(DosPathTest, PrefixesWin32PathTheFileFunctionsWouldNormalize)
{
  EXPECT_EQ(LR"(\\?\C:\a\..\b)", DosPath::fromNt(LR"(\??\C:\a\..\b)")->win32Path());
  EXPECT_EQ(LR"(\\?\C:\name.)", DosPath::fromNt(LR"(\??\C:\name.)")->win32Path());
}

TEST(DosPathTest, ConvertsToVerbatimWin32PathAtAnyLength)
{
  EXPECT_EQ(LR"(\\?\C:\dir)", DosPath::fromWin32(LR"(C:\dir)")->verbatimWin32Path());
  EXPECT_EQ(LR"(\\?\UNC\server\share\dir)",
            DosPath::fromWin32(LR"(\\server\share\dir)")->verbatimWin32Path());
}

TEST(DosPathTest, TellsVerbatimWin32Path)
{
  EXPECT_TRUE(isVerbatimWin32Path(LR"(\\?\C:\dir)"));
  EXPECT_TRUE(isVerbatimWin32Path(LR"(\??\C:\dir)"));
  EXPECT_FALSE(isVerbatimWin32Path(LR"(C:\dir)"));
  // the file functions normalize a local device path
  EXPECT_FALSE(isVerbatimWin32Path(LR"(\\.\C:\dir)"));
}

TEST(DosPathTest, ConvertsFullPathToWin32Path)
{
  EXPECT_EQ(LR"(\\?\C:\)" + longRelativePath(),
            toWin32Path(LR"(C:\)" + longRelativePath()));
  EXPECT_EQ(LR"(\\.\pipe\name)", toWin32Path(LR"(\\.\pipe\name)"));
}

int wmain(int argc, wchar_t** argv)
{
  if (argc > 1 && std::wstring_view(argv[1]) == L"--append-delta") {
    if (argc != 6) {
      return 2;
    }
    const std::wstring_view value(argv[3]);
    if (value.empty() || value.find_first_not_of(L"0123456789") != value.npos) {
      return 2;
    }
    const auto generation = std::wcstoull(argv[3], nullptr, 10);
    if (generation > UINT32_MAX) {
      return 2;
    }
    auto writer = DeltaShm::openReadWrite(argv[2], static_cast<uint32_t>(generation));
    return writer && writer->append(DeltaOp::UpsertFile, argv[4], argv[5]) ? 0 : 1;
  }
  auto logger = spdlog::stdout_logger_mt("usvfs");
  logger->set_level(spdlog::level::warn);
  testing::InitGoogleTest(&argc, argv);
  return RUN_ALL_TESTS();
}
