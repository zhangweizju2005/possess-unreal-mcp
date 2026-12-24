// McpCodeRevisionTools.cpp — git-managed source revision + UBT build + editor
// restart tools (WS-6), registered as the `manage_code` JsonFn tool family.
//
// Linux has no Live Coding module (WITH_LIVE_CODING == 0). The replacement
// loop is:
//   manage_code.checkpoint -> edit source -> manage_code.diff
//     -> manage_code.run_ubt (parsed diagnostics)
//     -> restart the editor -> verify over MCP
//   or manage_code.restore on failure.
//
// Path allowlist: Source/**, Config/**, Plugins/*/Source/** (relative to the
// project root). Intermediate/, Binaries/, Saved/ and .git are refused.

#include "MCP/Extensions/McpJsonFnAdapter.h"
#include "MCP/Extensions/McpCodeRevisionTools.h"
#include "MCP/McpSchemaBuilder.h"
#include "McpAutomationBridgeSubsystem.h"

#include "HAL/FileManager.h"
#include "HAL/PlatformProcess.h"
#include "HAL/PlatformTime.h"
#include "Misc/DateTime.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "Misc/ScopeLock.h"
#include "Misc/Guid.h"
#include "Misc/CommandLine.h"
#include "Misc/App.h"
#if WITH_EDITOR
#include "Editor.h"
#include "FileHelpers.h"
#endif
#include "Dom/JsonObject.h"
#include "Dom/JsonValue.h"

namespace
{
	FCriticalSection& CodeMutex()
	{
		static FCriticalSection Mutex;
		return Mutex;
	}

	FString ProjectRoot()
	{
		// Optional override (tests use a temporary git repository); defaults to
		// the current Unreal project directory.
		const FString Override = FPlatformMisc::GetEnvironmentVariable(TEXT("MCP_CODE_ROOT"));
		if (!Override.IsEmpty() && IFileManager::Get().DirectoryExists(*Override))
		{
			return FPaths::ConvertRelativePathToFull(Override);
		}
		return FPaths::ConvertRelativePathToFull(FPaths::ProjectDir());
	}

	bool RunGit(const FString& Args, FString& OutStdOut, FString& OutStdErr, int32& OutCode)
	{
		const FString FullArgs = FString::Printf(TEXT("-C \"%s\" %s"), *ProjectRoot(), *Args);
		return FPlatformProcess::ExecProcess(TEXT("git"), *FullArgs, &OutCode, &OutStdOut, &OutStdErr);
	}

	bool IsAllowedRelPath(const FString& Path)
	{
		if (Path.IsEmpty()) return false;
		FString Norm = Path;
		FPaths::NormalizeFilename(Norm);
		Norm = Norm.Replace(TEXT("\\"), TEXT("/"));
		if (Norm.Contains(TEXT("..")) || Norm.StartsWith(TEXT("/")))
		{
			return false;
		}
		if (Norm.StartsWith(TEXT("Intermediate/")) || Norm.StartsWith(TEXT("Binaries/")) ||
			Norm.StartsWith(TEXT("Saved/")) || Norm.StartsWith(TEXT(".git/")))
		{
			return false;
		}
		return Norm.StartsWith(TEXT("Source/")) || Norm.StartsWith(TEXT("Config/")) ||
			Norm.Contains(TEXT("/Source/"));
	}

	struct FCodeBuildState
	{
		FString BuildId;
		FString Status = TEXT("none");
		int32 ExitCode = -1;
		FString LogPath;
		FString Target;
		double StartedAt = 0.0;
		double CompletedAt = 0.0;
	};
	FCodeBuildState& LastBuild()
	{
		static FCodeBuildState S;
		return S;
	}

	struct FDiagnostic
	{
		FString File;
		int32 Line = 0;
		int32 Column = 0;
		FString Severity;
		FString Message;
	};

	// Parse compiler diagnostics:
	//   Clang:  path:line:col: error: message
	//   MSVC:   path(line): error C1234: message
	void ParseDiagnostics(const FString& Log, TArray<FDiagnostic>& Out, int32 MaxCount)
	{
		TArray<FString> Lines;
		Log.ParseIntoArray(Lines, TEXT("\n"), true);
		for (FString Line : Lines)
		{
			if (Out.Num() >= MaxCount) break;
			Line.RemoveFromEnd(TEXT("\r"));
			if (Line.Contains(TEXT("error:")))
			{
				// continue below
			}
			else if (Line.Contains(TEXT("warning:")))
			{
				// ignore warnings for the error list unless captured by caller
			}
			else
			{
				continue;
			}

			int32 ErrPos = Line.Find(TEXT("error:"));
			int32 WarnPos = Line.Find(TEXT("warning:"));
			FString Severity;
			int32 Pos = INDEX_NONE;
			if (ErrPos != INDEX_NONE && (WarnPos == INDEX_NONE || ErrPos < WarnPos))
			{
				Severity = TEXT("error");
				Pos = ErrPos;
			}
			else if (WarnPos != INDEX_NONE)
			{
				Severity = TEXT("warning");
				Pos = WarnPos;
			}
			if (Pos == INDEX_NONE) continue;

			const FString Prefix = Line.Left(Pos).TrimStartAndEnd();
			if (Prefix.StartsWith(TEXT("[")) || Prefix.StartsWith(TEXT("Running")) || Prefix.StartsWith(TEXT("In file")))
			{
				continue;
			}

			FDiagnostic D;
			D.Severity = Severity;
			D.Message = Line.Mid(Pos + Severity.Len() + 1).TrimStartAndEnd();

			if (Prefix.Contains(TEXT("(")) && Prefix.Contains(TEXT(")")))
			{
				int32 LParen = Prefix.Find(TEXT("("), ESearchCase::CaseSensitive, ESearchDir::FromEnd);
				int32 RParen = Prefix.Find(TEXT(")"), ESearchCase::CaseSensitive, ESearchDir::FromEnd);
				if (LParen != INDEX_NONE && RParen > LParen)
				{
					D.File = Prefix.Left(LParen).TrimStartAndEnd();
					D.Line = FCString::Atoi(*Prefix.Mid(LParen + 1, RParen - LParen - 1));
				}
			}
			else
			{
				TArray<FString> Parts;
				Prefix.ParseIntoArray(Parts, TEXT(":"), false);
				if (Parts.Num() >= 3)
				{
					D.Column = FCString::Atoi(*Parts.Last());
					D.Line = FCString::Atoi(*Parts[Parts.Num() - 2]);
					Parts.RemoveAt(Parts.Num() - 2, 2);
					D.File = FString::Join(Parts, TEXT(":")).TrimStartAndEnd();
				}
				else
				{
					D.File = Prefix;
				}
			}
			Out.Add(MoveTemp(D));
		}
	}

	FString BuildEnvironmentScript()
	{
		// The editor's HOME is redirected to the toolchain work cache by
		// tools/env.sh, so locate the work root from the project path instead:
		// <work>/SparkMH/SparkMH.uproject -> <work>.
		const FString ProjectDir = FPaths::ConvertRelativePathToFull(FPaths::ProjectDir());
		FString Work = FPaths::ConvertRelativePathToFull(ProjectDir / TEXT(".."));
		if (!IFileManager::Get().DirectoryExists(*(Work / TEXT("cache/linux-sdk"))))
		{
			// Fall back to the real user home layout.
			const FString UserHome = FPlatformMisc::GetEnvironmentVariable(TEXT("UE_REAL_HOME"));
			const FString Candidate = !UserHome.IsEmpty() ? UserHome / TEXT("ue-arm64-work") : FString();
			if (!Candidate.IsEmpty() && IFileManager::Get().DirectoryExists(*(Candidate / TEXT("cache/linux-sdk"))))
			{
				Work = Candidate;
			}
			else
			{
				return FString();
			}
		}
		const FString Cache = Work / TEXT("cache");
		return FString::Printf(
			TEXT("export LINUX_MULTIARCH_ROOT=\"%s/linux-sdk\" HOME=\"%s/home\" DOTNET_ROOT=\"%s/dotnet\" PATH=\"%s/dotnet:%s/clang/bin:$PATH\" UE_USE_SYSTEM_DOTNET=1 DOTNET_CLI_HOME=\"%s/dotnet-home\" NUGET_PACKAGES=\"%s/nuget\" UE_PYTHON_DIR=\"%s/third-party/python3\" UE_FBX_STUB_DIR=\"%s/fbx-stub\" XDG_CONFIG_HOME=\"%s/xdg-config\" XDG_DATA_HOME=\"%s/xdg-data\" XDG_CACHE_HOME=\"%s/xdg-cache\"; "),
			*Cache, *Cache, *Work, *Work, *Cache, *Cache, *Cache, *Cache, *Cache, *Cache, *Cache, *Cache);
	}
}

namespace McpCodeRevisionTools
{
	void RegisterAll();

	void RegisterAll()
	{
		static bool bRegistered = false;
		if (bRegistered)
		{
			return;
		}
		bRegistered = true;

		auto Register = [](const TCHAR* Action, const TCHAR* Description, EMcpCallFlags Flags,
			TFunction<void(FMcpSchemaBuilder&)> SchemaFn, FMcpJsonFn Fn)
		{
			FMcpSchemaBuilder B;
			if (SchemaFn) SchemaFn(B);
			TSharedPtr<FJsonObject> Schema = B.Build();
			FMcpJsonFnRegistry::RegisterJsonFnTool(TEXT("manage_code"), Action, Description, Schema, Flags, MoveTemp(Fn));
		};

		// --- git read-only -----------------------------------------------------
		Register(TEXT("status"), TEXT("git status (short) of the project working tree."),
			EMcpCallFlags::None, nullptr,
			[](const TSharedPtr<FJsonObject>&) -> FMcpResult
			{
				FString Out, Err; int32 Code = -1;
				RunGit(TEXT("status --short --branch"), Out, Err, Code);
				auto Data = MakeShared<FJsonObject>();
				Data->SetNumberField(TEXT("exitCode"), Code);
				Data->SetStringField(TEXT("output"), Out);
				if (!Err.IsEmpty()) Data->SetStringField(TEXT("stderr"), Err);
				return FMcpResult::Ok(Data, TEXT("git status"));
			});

		Register(TEXT("diff"), TEXT("git diff of the working tree or index, optionally limited to an allowed path."),
			EMcpCallFlags::None,
			[](FMcpSchemaBuilder& B)
			{
				B.String(TEXT("path"), TEXT("Optional relative path under Source/, Config/, or Plugins/*/Source/."));
				B.Bool(TEXT("staged"), TEXT("Show staged changes instead (git diff --cached)."));
			},
			[](const TSharedPtr<FJsonObject>& Args) -> FMcpResult
			{
				FString Path; bool bStaged = false;
				Args->TryGetStringField(TEXT("path"), Path);
				Args->TryGetBoolField(TEXT("staged"), bStaged);
				FString GitArgs = bStaged ? TEXT("diff --cached --stat") : TEXT("diff --stat");
				if (!Path.IsEmpty())
				{
					if (!IsAllowedRelPath(Path))
					{
						return FMcpResult::Error(TEXT("PATH_NOT_ALLOWED"),
							FString::Printf(TEXT("path '%s' is outside the allowed source/config allowlist"), *Path));
					}
					GitArgs += FString::Printf(TEXT(" -- \"%s\""), *Path);
				}
				FString Out, Err; int32 Code = -1;
				RunGit(GitArgs, Out, Err, Code);
				auto Data = MakeShared<FJsonObject>();
				Data->SetStringField(TEXT("stat"), Out);
				return FMcpResult::Ok(Data, TEXT("git diff"));
			});

		Register(TEXT("log"), TEXT("Recent git commits (hash, date, subject)."),
			EMcpCallFlags::None,
			[](FMcpSchemaBuilder& B)
			{
				B.Integer(TEXT("count"), TEXT("How many commits to list (default 10, max 50)."));
			},
			[](const TSharedPtr<FJsonObject>& Args) -> FMcpResult
			{
				int32 Count = 10;
				Args->TryGetNumberField(TEXT("count"), Count);
				Count = FMath::Clamp(Count, 1, 50);
				FString Out, Err; int32 Code = -1;
				RunGit(FString::Printf(TEXT("log -n %d --pretty=format:\"%%h %%ad %%s\" --date=short"), Count), Out, Err, Code);
				auto Data = MakeShared<FJsonObject>();
				Data->SetStringField(TEXT("log"), Out);
				return FMcpResult::Ok(Data, TEXT("git log"));
			});

		// --- checkpoints (git refs) -------------------------------------------
		Register(TEXT("checkpoint"), TEXT("Create a lightweight checkpoint ref (refs/possess/checkpoints/<label>) at HEAD."),
			EMcpCallFlags::Mutating | EMcpCallFlags::NonTransactional,
			[](FMcpSchemaBuilder& B)
			{
				B.String(TEXT("label"), TEXT("Checkpoint label (letters, digits, dash, underscore)."));
				B.Required({TEXT("label")});
			},
			[](const TSharedPtr<FJsonObject>& Args) -> FMcpResult
			{
				FString Label;
				Args->TryGetStringField(TEXT("label"), Label);
				if (Label.IsEmpty()) return FMcpResult::Error(TEXT("INVALID_ARGUMENT"), TEXT("label is required"));
				for (TCHAR C : Label)
				{
					if (!FChar::IsAlnum(C) && C != '_' && C != '-')
					{
						return FMcpResult::Error(TEXT("INVALID_ARGUMENT"), TEXT("label may contain only letters, digits, '_' and '-'"));
					}
				}
				const FString Ref = FString::Printf(TEXT("refs/possess/checkpoints/%s"), *Label);
				FString Out, Err, HeadHash; int32 Code = -1;
				RunGit(FString::Printf(TEXT("update-ref %s HEAD"), *Ref), Out, Err, Code);
				if (Code != 0) return FMcpResult::Error(TEXT("GIT_FAILED"), Err);
				RunGit(TEXT("rev-parse --short HEAD"), HeadHash, Err, Code);
				auto Data = MakeShared<FJsonObject>();
				Data->SetStringField(TEXT("ref"), Ref);
				Data->SetStringField(TEXT("commit"), HeadHash.TrimStartAndEnd());
				return FMcpResult::Ok(Data, FString::Printf(TEXT("checkpoint '%s' created"), *Label));
			});

		Register(TEXT("restore"), TEXT("Restore working-tree files to a checkpoint ref (git restore --source)."),
			EMcpCallFlags::Mutating | EMcpCallFlags::NonTransactional,
			[](FMcpSchemaBuilder& B)
			{
				B.String(TEXT("label"), TEXT("Checkpoint label to restore from."));
				B.String(TEXT("path"), TEXT("Optional allowed path to restore (default: all tracked changes)."));
				B.Required({TEXT("label")});
			},
			[](const TSharedPtr<FJsonObject>& Args) -> FMcpResult
			{
				FString Label, Path;
				Args->TryGetStringField(TEXT("label"), Label);
				Args->TryGetStringField(TEXT("path"), Path);
				if (Label.IsEmpty()) return FMcpResult::Error(TEXT("INVALID_ARGUMENT"), TEXT("label is required"));
				if (!Path.IsEmpty() && !IsAllowedRelPath(Path))
				{
					return FMcpResult::Error(TEXT("PATH_NOT_ALLOWED"), FString::Printf(TEXT("path '%s' is not allowed"), *Path));
				}
				const FString Ref = FString::Printf(TEXT("refs/possess/checkpoints/%s"), *Label);
				FString Out, Err; int32 Code = -1;
				const FString PathArg = Path.IsEmpty() ? TEXT(".") : FString::Printf(TEXT("\"%s\""), *Path);
				RunGit(FString::Printf(TEXT("restore --source %s --worktree %s"), *Ref, *PathArg), Out, Err, Code);
				if (Code != 0) return FMcpResult::Error(TEXT("GIT_FAILED"), Err.IsEmpty() ? Out : Err);
				return FMcpResult::Ok(MakeShared<FJsonObject>(), TEXT("restored from checkpoint"));
			});

		Register(TEXT("export_patch"), TEXT("Write a unified diff of working-tree changes to Saved/McpPatches for external review."),
			EMcpCallFlags::None,
			[](FMcpSchemaBuilder& B)
			{
				B.Bool(TEXT("staged"), TEXT("Export staged changes instead of the working tree."));
			},
			[](const TSharedPtr<FJsonObject>& Args) -> FMcpResult
			{
				bool bStaged = false;
				Args->TryGetBoolField(TEXT("staged"), bStaged);
				FString Out, Err; int32 Code = -1;
				RunGit(bStaged ? TEXT("diff --cached") : TEXT("diff"), Out, Err, Code);
				const FString Dir = FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("McpPatches"));
				IFileManager::Get().MakeDirectory(*Dir, true);
				const FString Path = Dir / FString::Printf(TEXT("possess_%s.patch"), *FDateTime::Now().ToString(TEXT("%Y%m%d_%H%M%S")));
				FFileHelper::SaveStringToFile(Out, *Path);
				auto Data = MakeShared<FJsonObject>();
				Data->SetStringField(TEXT("path"), Path);
				Data->SetNumberField(TEXT("bytes"), Out.Len());
				return FMcpResult::Ok(Data, TEXT("patch exported"));
			});

		Register(TEXT("apply_patch"), TEXT("Apply a unified diff patch via git apply --check then apply. Patch file must be under the project or Saved/McpPatches."),
			EMcpCallFlags::Mutating | EMcpCallFlags::NonTransactional,
			[](FMcpSchemaBuilder& B)
			{
				B.String(TEXT("path"), TEXT("Absolute path to the .patch file (must be under the project root or Saved/McpPatches)."));
				B.Required({TEXT("path")});
			},
			[](const TSharedPtr<FJsonObject>& Args) -> FMcpResult
			{
				FString Path;
				Args->TryGetStringField(TEXT("path"), Path);
				if (Path.IsEmpty())
				{
					return FMcpResult::Error(TEXT("INVALID_ARGUMENT"), TEXT("path is required"));
				}
				const FString FullPath = FPaths::ConvertRelativePathToFull(Path);
				const FString FullProject = ProjectRoot();
				// Keep Saved/ relative to the active root (MCP_CODE_ROOT in tests).
				const FString FullSaved = FPaths::ConvertRelativePathToFull(FullProject / TEXT("Saved"));
				const bool bUnderProject = FPaths::IsUnderDirectory(FullPath, FullProject);
				const bool bUnderSaved = FPaths::IsUnderDirectory(FullPath, FullSaved);
				if (!bUnderProject && !bUnderSaved)
				{
					return FMcpResult::Error(TEXT("PATH_NOT_ALLOWED"),
						FString::Printf(TEXT("patch path '%s' must be under the project root or Saved/"), *Path));
				}
				if (!FullPath.EndsWith(TEXT(".patch")) && !FullPath.EndsWith(TEXT(".diff")))
				{
					return FMcpResult::Error(TEXT("INVALID_ARGUMENT"),
						TEXT("patch path must end with .patch or .diff"));
				}
				if (!IFileManager::Get().FileExists(*FullPath))
				{
					return FMcpResult::Error(TEXT("FILE_NOT_FOUND"), FString::Printf(TEXT("patch not found: %s"), *FullPath));
				}
				FString Out, Err; int32 Code = -1;
				RunGit(FString::Printf(TEXT("apply --check --whitespace=nowarn \"%s\""), *FullPath), Out, Err, Code);
				if (Code != 0) return FMcpResult::Error(TEXT("PATCH_CHECK_FAILED"), Err.IsEmpty() ? Out : Err);
				RunGit(FString::Printf(TEXT("apply --whitespace=nowarn \"%s\""), *FullPath), Out, Err, Code);
				if (Code != 0) return FMcpResult::Error(TEXT("PATCH_APPLY_FAILED"), Err.IsEmpty() ? Out : Err);
				return FMcpResult::Ok(MakeShared<FJsonObject>(), TEXT("patch applied"));
			});

		Register(TEXT("commit"), TEXT("Stage allowed paths and create a git commit."),
			EMcpCallFlags::Mutating | EMcpCallFlags::NonTransactional,
			[](FMcpSchemaBuilder& B)
			{
				B.String(TEXT("message"), TEXT("Commit message."));
				B.String(TEXT("path"), TEXT("Optional allowed path to stage."));
				B.Required({TEXT("message")});
			},
			[](const TSharedPtr<FJsonObject>& Args) -> FMcpResult
			{
				FString Message, Path;
				Args->TryGetStringField(TEXT("message"), Message);
				Args->TryGetStringField(TEXT("path"), Path);
				if (Message.IsEmpty()) return FMcpResult::Error(TEXT("INVALID_ARGUMENT"), TEXT("message is required"));
				if (!Path.IsEmpty() && !IsAllowedRelPath(Path))
				{
					return FMcpResult::Error(TEXT("PATH_NOT_ALLOWED"), FString::Printf(TEXT("path '%s' is not allowed"), *Path));
				}
				FString Out, Err; int32 Code = -1;
				if (Path.IsEmpty())
				{
					RunGit(TEXT("add -A -- Source Config"), Out, Err, Code);
					RunGit(TEXT("add -A -- \"Plugins/*/Source\""), Out, Err, Code);
				}
				else
				{
					RunGit(FString::Printf(TEXT("add -A -- \"%s\""), *Path), Out, Err, Code);
				}
				const FString SafeMsg = Message.Replace(TEXT("\""), TEXT("'"));
				RunGit(FString::Printf(TEXT("commit -m \"%s\""), *SafeMsg), Out, Err, Code);
				if (Code != 0) return FMcpResult::Error(TEXT("GIT_FAILED"), Err.IsEmpty() ? Out : Err);
				auto Data = MakeShared<FJsonObject>();
				Data->SetStringField(TEXT("output"), Out);
				return FMcpResult::Ok(Data, TEXT("commit created"));
			});

		// --- UBT build + diagnostics ------------------------------------------
		Register(TEXT("run_ubt"), TEXT("Run a UBT build (Linux ARM64 toolchain env injected) and parse diagnostics into file/line/column/severity/message. When wait=false the build runs detached and get_build_status polls completion."),
			EMcpCallFlags::Mutating | EMcpCallFlags::NonTransactional,
			[](FMcpSchemaBuilder& B)
			{
				B.String(TEXT("target"), TEXT("UBT target (default <Project>Editor)."));
				B.String(TEXT("platform"), TEXT("Platform token (default Linux)."));
				B.String(TEXT("configuration"), TEXT("Configuration (default Development)."));
				B.Bool(TEXT("wait"), TEXT("Wait for the build to finish (default false). When false, returns immediately with status=running; poll get_build_status. wait=true blocks the editor game thread for up to timeoutSeconds."));
				B.Integer(TEXT("timeoutSeconds"), TEXT("Max seconds to wait when wait=true (default 600, max 1200)."));
				B.Bool(TEXT("noUBA"), TEXT("Pass -NoUBA (default true)."));
				B.Integer(TEXT("maxActions"), TEXT("MaxParallelActions (default 20)."));
			},
			[](const TSharedPtr<FJsonObject>& Args) -> FMcpResult
			{
				FString Target, Platform, Configuration;
				bool bWait = false, bNoUBA = true;
				int32 MaxActions = 20;
				int32 TimeoutSeconds = 600;
				Args->TryGetStringField(TEXT("target"), Target);
				Args->TryGetStringField(TEXT("platform"), Platform);
				Args->TryGetStringField(TEXT("configuration"), Configuration);
				Args->TryGetBoolField(TEXT("wait"), bWait);
				Args->TryGetNumberField(TEXT("timeoutSeconds"), TimeoutSeconds);
				Args->TryGetBoolField(TEXT("noUBA"), bNoUBA);
				Args->TryGetNumberField(TEXT("maxActions"), MaxActions);
				if (Target.IsEmpty())
				{
					Target = FString::Printf(TEXT("%sEditor"), *FPaths::GetBaseFilename(FPaths::GetProjectFilePath()));
				}
				if (Platform.IsEmpty()) Platform = TEXT("Linux");
				if (Configuration.IsEmpty()) Configuration = TEXT("Development");
				MaxActions = FMath::Clamp(MaxActions, 1, 32);
				TimeoutSeconds = FMath::Clamp(TimeoutSeconds, 1, 1200);

				// These values are interpolated into a bash script; keep them to
				// plain identifiers and known platform/config tokens.
				auto IsSafeBuildToken = [](const FString& Value) -> bool
				{
					if (Value.IsEmpty() || Value.Len() > 64) return false;
					for (const TCHAR C : Value)
					{
						if (!FChar::IsAlnum(C) && C != TEXT('_') && C != TEXT('-') && C != TEXT('.')) return false;
					}
					return true;
				};
				static const TSet<FString> KnownPlatforms = {TEXT("Linux"), TEXT("Win64"), TEXT("Mac")};
				static const TSet<FString> KnownConfigurations = {
					TEXT("Development"), TEXT("DebugGame"), TEXT("Shipping"), TEXT("Test")};
				if (!IsSafeBuildToken(Target))
				{
					return FMcpResult::Error(TEXT("INVALID_ARGUMENT"),
						FString::Printf(TEXT("target '%s' must be an alphanumeric/underscore target name"), *Target));
				}
				if (!KnownPlatforms.Contains(Platform))
				{
					return FMcpResult::Error(TEXT("INVALID_ARGUMENT"),
						FString::Printf(TEXT("platform '%s' is not one of Linux/Win64/Mac"), *Platform));
				}
				if (!KnownConfigurations.Contains(Configuration))
				{
					return FMcpResult::Error(TEXT("INVALID_ARGUMENT"),
						FString::Printf(TEXT("configuration '%s' is not one of Development/DebugGame/Shipping/Test"), *Configuration));
				}

				const FString BuildSh = FPaths::Combine(FPaths::EngineDir(), TEXT("Build/BatchFiles/Linux/Build.sh"));
				if (!IFileManager::Get().FileExists(*BuildSh))
				{
					return FMcpResult::Error(TEXT("UBT_NOT_FOUND"), FString::Printf(TEXT("UBT not found: %s"), *BuildSh));
				}
				const FString ProjectPath = FPaths::GetProjectFilePath();
				const FString LogDir = FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("McpBuilds"));
				IFileManager::Get().MakeDirectory(*LogDir, true);
				const FString BuildId = FString::Printf(TEXT("codebuild_%s"), *FGuid::NewGuid().ToString(EGuidFormats::Digits).Left(10));
				const FString LogPath = LogDir / FString::Printf(TEXT("%s.log"), *BuildId);

				const FString Params = FString::Printf(
					TEXT("-Target=\"%s %s %s\" -Project=\"%s\" %s -MaxParallelActions=%d -WaitMutex"),
					*Target, *Platform, *Configuration, *ProjectPath,
					bNoUBA ? TEXT("-NoUBA") : TEXT(""), MaxActions);

				{
					FScopeLock Lock(&CodeMutex());
					FCodeBuildState& B = LastBuild();
					B = FCodeBuildState();
					B.BuildId = BuildId;
					B.Status = TEXT("running");
					B.LogPath = LogPath;
					B.Target = Target + TEXT(" ") + Platform + TEXT(" ") + Configuration;
					B.StartedAt = FPlatformTime::Seconds();
				}

				// Write the command to a script file: passing nested quotes through
				// CreateProc's argument splitting is fragile. The script writes the
				// real shell exit code to <log>.rc so get_build_status can poll it.
				const FString EnvPrefix = BuildEnvironmentScript();
				const FString ScriptPath = LogPath + TEXT(".sh");
				const FString Script = FString::Printf(
					TEXT("#!/bin/bash\n%s\"%s\" %s > \"%s\" 2>&1\necho $? > \"%s.rc\"\n"),
					*EnvPrefix, *BuildSh, *Params, *LogPath, *LogPath);
				FFileHelper::SaveStringToFile(Script, *ScriptPath);

				uint32 Pid = 0;
				FProcHandle Proc = FPlatformProcess::CreateProc(
					TEXT("/bin/bash"), *ScriptPath,
					true, false, false, &Pid, 0, nullptr, nullptr);

				if (!Proc.IsValid())
				{
					FScopeLock Lock(&CodeMutex());
					LastBuild().Status = TEXT("failed");
					LastBuild().ExitCode = -1;
					LastBuild().CompletedAt = FPlatformTime::Seconds();
					return FMcpResult::Error(TEXT("BUILD_LAUNCH_FAILED"), TEXT("Failed to launch UBT build process"));
				}

				auto CollectDiagnostics = [&](const bool bFinished, int32 ExitCode) -> TSharedPtr<FJsonObject>
				{
					{
						FScopeLock Lock(&CodeMutex());
						FCodeBuildState& B = LastBuild();
						B.ExitCode = ExitCode;
						B.Status = (!bFinished) ? TEXT("timeout") : (ExitCode == 0 ? TEXT("succeeded") : TEXT("failed"));
						B.CompletedAt = FPlatformTime::Seconds();
					}

					FString LogText;
					FFileHelper::LoadFileToString(LogText, *LogPath);
					TArray<FDiagnostic> Diags;
					ParseDiagnostics(LogText, Diags, 100);
					int32 Errors = 0, Warnings = 0;
					for (const FDiagnostic& D : Diags)
					{
						if (D.Severity == TEXT("error")) ++Errors; else ++Warnings;
					}

					auto Data = MakeShared<FJsonObject>();
					{
						FScopeLock Lock(&CodeMutex());
						const FCodeBuildState& B = LastBuild();
						Data->SetStringField(TEXT("buildId"), B.BuildId);
						Data->SetStringField(TEXT("status"), B.Status);
						Data->SetNumberField(TEXT("exitCode"), B.ExitCode);
						Data->SetStringField(TEXT("logPath"), B.LogPath);
						Data->SetStringField(TEXT("target"), B.Target);
					}
					Data->SetNumberField(TEXT("errorCount"), Errors);
					Data->SetNumberField(TEXT("warningCount"), Warnings);
					TArray<TSharedPtr<FJsonValue>> Arr;
					for (const FDiagnostic& D : Diags)
					{
						auto O = MakeShared<FJsonObject>();
						O->SetStringField(TEXT("file"), D.File);
						O->SetNumberField(TEXT("line"), D.Line);
						O->SetNumberField(TEXT("column"), D.Column);
						O->SetStringField(TEXT("severity"), D.Severity);
						O->SetStringField(TEXT("message"), D.Message);
						Arr.Add(MakeShared<FJsonValueObject>(O));
					}
					Data->SetArrayField(TEXT("diagnostics"), Arr);
					Data->SetBoolField(TEXT("finished"), bFinished);
					Data->SetBoolField(TEXT("timedOut"), !bFinished);
					return Data;
				};

				if (!bWait)
				{
					FPlatformProcess::CloseProc(Proc);
					auto Data = MakeShared<FJsonObject>();
					{
						FScopeLock Lock(&CodeMutex());
						const FCodeBuildState& B = LastBuild();
						Data->SetStringField(TEXT("buildId"), B.BuildId);
						Data->SetStringField(TEXT("status"), B.Status);
						Data->SetStringField(TEXT("logPath"), B.LogPath);
						Data->SetStringField(TEXT("target"), B.Target);
					}
					Data->SetNumberField(TEXT("pid"), static_cast<double>(Pid));
					Data->SetBoolField(TEXT("wait"), false);
					return FMcpResult::Ok(Data, TEXT("UBT build started (wait=false). Poll get_build_status for completion."));
				}

				bool bFinished = false;
				int32 ExitCode = -1;
				const double StartWait = FPlatformTime::Seconds();
				while (Proc.IsValid() && FPlatformTime::Seconds() - StartWait < static_cast<double>(TimeoutSeconds))
				{
					if (!FPlatformProcess::IsProcRunning(Proc))
					{
						FPlatformProcess::GetProcReturnCode(Proc, &ExitCode);
						bFinished = true;
						break;
					}
					FPlatformProcess::Sleep(0.25f);
				}
				const bool bTimedOut = !bFinished;
				if (Proc.IsValid())
				{
					if (bTimedOut)
					{
						// Do not leave a runaway build consuming the machine; the
						// wait loop is game-thread blocking, so a timeout must end
						// the process, not just stop watching it.
						FPlatformProcess::TerminateProc(Proc, true);
					}
					FPlatformProcess::CloseProc(Proc);
				}
				if (bFinished)
				{
					// Read the real shell exit code from the rc file (CreateProc's
					// return code reflects bash, which exits 0 regardless).
					FString RcText;
					if (FFileHelper::LoadFileToString(RcText, *(LogPath + TEXT(".rc"))))
					{
						ExitCode = FCString::Atoi(*RcText.TrimStartAndEnd());
					}
				}

				TSharedPtr<FJsonObject> Data = CollectDiagnostics(bFinished, ExitCode);

				int32 Errors = 0;
				Data->TryGetNumberField(TEXT("errorCount"), Errors);
				if (Errors > 0 || (!bFinished) || ExitCode != 0)
				{
					FString StatusStr;
					Data->TryGetStringField(TEXT("status"), StatusStr);
					FMcpResult R = FMcpResult::Error(TEXT("BUILD_FAILED"),
						FString::Printf(TEXT("UBT build %s (exit %d, %d errors)"),
							*StatusStr, ExitCode, Errors));
					R.Data = Data;
					return R;
				}
				int32 Warnings = 0;
				Data->TryGetNumberField(TEXT("warningCount"), Warnings);
				return FMcpResult::Ok(Data, FString::Printf(TEXT("UBT build succeeded (%d warnings)"), Warnings));
			});

		Register(TEXT("get_build_status"), TEXT("Status of the last manage_code.run_ubt build (status, exitCode, logPath). Polls the .rc file when a wait=false build is still running."),
			EMcpCallFlags::None, nullptr,
			[](const TSharedPtr<FJsonObject>&) -> FMcpResult
			{
				FScopeLock Lock(&CodeMutex());
				FCodeBuildState& B = LastBuild();
				if (B.BuildId.IsEmpty())
				{
					auto Data = MakeShared<FJsonObject>();
					Data->SetStringField(TEXT("status"), TEXT("no_builds"));
					return FMcpResult::Ok(Data, TEXT("No manage_code build has been started"));
				}

				// Refresh async builds: the launcher script writes <log>.rc on exit.
				// A timed-out wait leaves the process detached, so keep polling
				// its .rc too instead of freezing the status at "timeout".
				if ((B.Status == TEXT("running") || B.Status == TEXT("timeout")) && !B.LogPath.IsEmpty())
				{
					const FString RcPath = B.LogPath + TEXT(".rc");
					FString RcText;
					if (FFileHelper::LoadFileToString(RcText, *RcPath))
					{
						B.ExitCode = FCString::Atoi(*RcText.TrimStartAndEnd());
						B.Status = (B.ExitCode == 0) ? TEXT("succeeded") : TEXT("failed");
						B.CompletedAt = FPlatformTime::Seconds();
					}
				}

				auto Data = MakeShared<FJsonObject>();
				Data->SetStringField(TEXT("buildId"), B.BuildId);
				Data->SetStringField(TEXT("status"), B.Status);
				Data->SetNumberField(TEXT("exitCode"), B.ExitCode);
				Data->SetStringField(TEXT("logPath"), B.LogPath);
				Data->SetStringField(TEXT("target"), B.Target);
				Data->SetBoolField(TEXT("finished"), B.Status == TEXT("succeeded") || B.Status == TEXT("failed"));
				if (B.CompletedAt > 0.0)
				{
					Data->SetNumberField(TEXT("durationSeconds"), B.CompletedAt - B.StartedAt);
				}
				return FMcpResult::Ok(Data, TEXT("build status"));
			});

		Register(TEXT("editor_restart"), TEXT("Restart the running Unreal editor (Linux replacement for Live Coding): save dirty packages, schedule a clean exit, and a detached watcher waits for THIS pid to exit then relaunches the editor with the same command line (or explicit flags for -nullrhi/commandlet runs)."),
			EMcpCallFlags::Mutating | EMcpCallFlags::NonTransactional,
			[](FMcpSchemaBuilder& B)
			{
				B.Bool(TEXT("save"), TEXT("Save dirty packages first (default true)."));
				B.Bool(TEXT("wait"), TEXT("Relaunch mode: reuse the current process command line when it contains -RenderOffscreen/-nullrhi; otherwise use -vulkan -RenderOffscreen -unattended (default true)."));
			},
			[](const TSharedPtr<FJsonObject>& Args) -> FMcpResult
			{
				const FString EditorExe = FPaths::ConvertRelativePathToFull(FPaths::EngineDir() / TEXT("Binaries/Linux/UnrealEditor"));
				const FString ProjectPath = FPaths::GetProjectFilePath();
				const uint32 Pid = FPlatformProcess::GetCurrentProcessId();

				bool bSave = true;
				Args->TryGetBoolField(TEXT("save"), bSave);
				bool bSaved = false;
				FString SaveMessage;
#if WITH_EDITOR
				if (bSave && GIsEditor)
				{
					// Prompt-free save of dirty map/content packages before exit.
					bSaved = FEditorFileUtils::SaveDirtyPackages(
						/*bPromptUserToSave=*/false, /*bSaveMapPackages=*/true,
						/*bSaveContentPackages=*/true, /*bFastSave=*/false,
						/*bNotifyNoPackagesSaved=*/false, /*bCanBeDeclined=*/false);
					SaveMessage = bSaved ? TEXT("dirty packages saved") : TEXT("SaveDirtyPackages failed (continuing)");
				}
#endif

				// Relaunch arguments: reuse the editor's own flags when it was
				// started headless/offscreen (so a -nullrhi test editor comes back
				// the same way); otherwise prefer the interactive offscreen launch
				// used by tools/editor.sh.
				FString RelaunchArgs;
				{
					const FString CmdLine = FCommandLine::Get();
					bool bNullRhi = CmdLine.Contains(TEXT("-nullrhi"));
					bool bRenderOffscreen = CmdLine.Contains(TEXT("-RenderOffscreen"));
					if (bNullRhi)
					{
						RelaunchArgs = FString::Printf(TEXT("\"%s\" -nullrhi -unattended -nosplash -NoLoadingScreen"), *ProjectPath);
					}
					else if (bRenderOffscreen || CmdLine.Contains(TEXT("-vulkan")))
					{
						RelaunchArgs = FString::Printf(TEXT("\"%s\" -vulkan -RenderOffscreen -unattended -nosplash -NoLoadingScreen"), *ProjectPath);
					}
					else
					{
						RelaunchArgs = FString::Printf(TEXT("\"%s\" -vulkan -RenderOffscreen -unattended -nosplash -NoLoadingScreen"), *ProjectPath);
					}
				}

				// Detached watcher: waits for THIS pid then relaunches. Uses setsid so
				// it survives the editor's own process-group teardown, and writes its
				// log + pid to Saved/McpRestart so the E2E can be inspected.
				const FString RestartDir = FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("McpRestart"));
				IFileManager::Get().MakeDirectory(*RestartDir, true);
				const FString RestartLog = RestartDir / TEXT("relaunch.log");
				const FString WatcherScript = RestartDir / TEXT("relaunch.sh");
				const FString ScriptBody = FString::Printf(
					TEXT("#!/bin/bash\n")
					TEXT("# manage_code.editor_restart watcher (pid %u)\n")
					TEXT("echo \"watcher started $(date -Is) waiting for %u\" >> \"%s\"\n")
					TEXT("while kill -0 %u 2>/dev/null; do sleep 1; done\n")
					TEXT("echo \"editor %u exited $(date -Is), relaunching\" >> \"%s\"\n")
					TEXT("nohup \"%s\" %s >> \"%s\" 2>&1 &\n")
					TEXT("echo $! > \"%s/relaunch.pid\"\n")
					TEXT("echo \"relaunch pid $(cat \"%s/relaunch.pid\") $(date -Is)\" >> \"%s\"\n"),
					Pid, Pid, *RestartLog, Pid, Pid, *RestartLog, *EditorExe, *RelaunchArgs,
					*RestartLog, *RestartDir, *RestartDir, *RestartLog);
				FFileHelper::SaveStringToFile(ScriptBody, *WatcherScript);
				uint32 ChildPid = 0;
				FPlatformProcess::CreateProc(TEXT("/bin/bash"),
					*FString::Printf(TEXT("\"%s\""), *WatcherScript),
					true, false, false, &ChildPid, 0, nullptr, nullptr);

				// Schedule the actual exit after the response has been captured and
				// sent (2s gives the transport thread time to write + close).
				FTSTicker::GetCoreTicker().AddTicker(FTickerDelegate::CreateLambda([Pid](float) -> bool
				{
					UE_LOG(LogTemp, Log, TEXT("manage_code.editor_restart: exiting editor pid %u now"), Pid);
					FPlatformMisc::RequestExit(false);
					return false;
				}), 2.0f);

				auto Data = MakeShared<FJsonObject>();
				Data->SetNumberField(TEXT("pid"), Pid);
				Data->SetBoolField(TEXT("saveRequested"), bSave);
				Data->SetBoolField(TEXT("saved"), bSaved);
				if (!SaveMessage.IsEmpty()) Data->SetStringField(TEXT("saveMessage"), SaveMessage);
				Data->SetStringField(TEXT("relaunchArgs"), RelaunchArgs);
				Data->SetStringField(TEXT("watcherScript"), WatcherScript);
				Data->SetStringField(TEXT("watcherLog"), RestartLog);
				Data->SetNumberField(TEXT("watcherPid"), ChildPid);
				Data->SetStringField(TEXT("reason"), TEXT("editor exits in 2s; watcher relaunches after exit"));
				return FMcpResult::Ok(Data, TEXT("editor restart scheduled"));
			});

		Register(TEXT("wait_editor_ready"), TEXT("Confirm the MCP endpoint is reachable (returns immediately when called through the editor)."),
			EMcpCallFlags::None, nullptr,
			[](const TSharedPtr<FJsonObject>&) -> FMcpResult
			{
				auto Data = MakeShared<FJsonObject>();
				Data->SetBoolField(TEXT("ready"), true);
				return FMcpResult::Ok(Data, TEXT("Editor MCP endpoint is ready"));
			});
	}
}
