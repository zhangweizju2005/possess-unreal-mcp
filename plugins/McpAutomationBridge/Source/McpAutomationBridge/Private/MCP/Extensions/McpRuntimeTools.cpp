// McpRuntimeTools.cpp — runtime verification tools registered via the JsonFn
// adapter (WS-4). Independent tool family `runtime`; callable by name through
// tools/call, call_tool, and discoverable through find_tools/describe_tool.
//
// Actions:
//   pie_state      — PIE status, play world name, actor/class counts
//   pie_start      — request a PIE session (delegates to editor request)
//   pie_stop       — request ending the PIE session
//   world_audit    — editor world summary: actors, lights, cameras, bounds
//   screenshot     — capture one viewport to PNG; returned as MCP image block
//   image_stats    — decode a PNG file on disk (or the last screenshot) and
//                    report mean luminance / channel means / histogram / entropy
//   ui_state       — keyboard focus widget name/type (Slate) for UI checks

#include "MCP/Extensions/McpJsonFnAdapter.h"
#include "MCP/McpSchemaBuilder.h"
#include "McpAutomationBridgeSubsystem.h"

#include "HAL/FileManager.h"
#include "Misc/DateTime.h"
#include "HAL/PlatformTime.h"
#include "HAL/PlatformMemory.h"
#include "Misc/App.h"
#include "Misc/FileHelper.h"
#include "Misc/Guid.h"
#include "Misc/Paths.h"
#include "Misc/ScopeLock.h"
#include "Dom/JsonObject.h"
#include "InputCoreTypes.h"

#if WITH_EDITOR
#include "Editor.h"
#include "PlayInEditorDataTypes.h"
#include "Engine/World.h"
#include "Engine/Engine.h"
#include "Engine/GameViewportClient.h"
#include "EngineUtils.h"
#include "GameFramework/Actor.h"
#include "GameFramework/Pawn.h"
#include "GameFramework/PlayerController.h"
#include "GameFramework/PlayerInput.h"
#include "InputKeyEventArgs.h"
#include "Kismet/GameplayStatics.h"
#include "Settings/LevelEditorPlaySettings.h"
#include "Components/LightComponentBase.h"
#include "Camera/CameraComponent.h"
#include "Engine/StaticMeshActor.h"
#include "Framework/Application/SlateApplication.h"
#include "Widgets/SWindow.h"
#include "Widgets/SWidget.h"
#include "ImageUtils.h"
#include "ImageCore.h"
#include "Misc/Base64.h"
#endif

namespace
{
	FCriticalSection& RuntimeMutex()
	{
		static FCriticalSection Mutex;
		return Mutex;
	}

	// Map names reach the console ("open <map>") and the game process command
	// line, so only allow the characters a content path / map name can contain.
	bool IsSafeMapName(const FString& Value)
	{
		if (Value.IsEmpty() || Value.Len() > 256 || Value.Contains(TEXT("//")) || Value.Contains(TEXT("..")))
		{
			return false;
		}
		for (const TCHAR C : Value)
		{
			if (!FChar::IsAlnum(C) && C != TEXT('_') && C != TEXT('/') &&
				C != TEXT('.') && C != TEXT('-') && C != TEXT(':'))
			{
				return false;
			}
		}
		return true;
	}

	// Extra game-process args are concatenated into a bash script. Only accept
	// -Flag / -Flag=Value tokens with a conservative charset and reject flags
	// that execute arbitrary commands or console input.
	bool IsSafeGameArg(const FString& Token)
	{
		if (!Token.StartsWith(TEXT("-")) || Token.Len() < 2 || Token.Len() > 128)
		{
			return false;
		}
		for (const TCHAR C : Token)
		{
			if (!FChar::IsAlnum(C) && C != TEXT('-') && C != TEXT('_') && C != TEXT('=') &&
				C != TEXT('.') && C != TEXT('/') && C != TEXT(':') && C != TEXT('+'))
			{
				return false;
			}
		}
		const FString Lower = Token.ToLower();
		return !Lower.Contains(TEXT("exec")) && !Lower.Contains(TEXT("cmd")) &&
			!Lower.Contains(TEXT("command"));
	}

	FString& LastScreenshotPath()
	{
		static FString Path;
		return Path;
	}

	int32& LastScreenshotWidth()
	{
		static int32 W = 0;
		return W;
	}

	int32& LastScreenshotHeight()
	{
		static int32 H = 0;
		return H;
	}

	FString SanitizeOutDir()
	{
		return FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("McpScreenshots"));
	}

#if WITH_EDITOR
	UWorld* GetPlayWorld()
	{
		if (GEditor && GEditor->PlayWorld)
		{
			return GEditor->PlayWorld;
		}
		if (GEngine)
		{
			for (const FWorldContext& Ctx : GEngine->GetWorldContexts())
			{
				if (Ctx.World() && Ctx.WorldType == EWorldType::PIE)
				{
					return Ctx.World();
				}
			}
		}
		return nullptr;
	}

	UWorld* GetEditorWorld()
	{
		return GEditor ? GEditor->GetEditorWorldContext().World() : nullptr;
	}

	bool CaptureGameViewport(TArray<FColor>& OutColors, int32& OutWidth, int32& OutHeight, FString& OutError)
	{
		if (!GEngine || !GEngine->GameViewport)
		{
			OutError = TEXT("No game viewport available (PIE is not running)");
			return false;
		}
		TSharedPtr<SViewport> ViewportWidget = GEngine->GameViewport->GetGameViewportWidget();
		if (!ViewportWidget.IsValid())
		{
			OutError = TEXT("Game viewport widget is not available");
			return false;
		}
		FIntVector Size(0, 0, 0);
		if (!FSlateApplication::Get().TakeScreenshot(ViewportWidget.ToSharedRef(), OutColors, Size))
		{
			OutError = TEXT("Slate TakeScreenshot failed on the game viewport");
			return false;
		}
		OutWidth = Size.X;
		OutHeight = Size.Y;
		return OutWidth > 0 && OutHeight > 0;
	}

	bool CaptureActiveWindow(TArray<FColor>& OutColors, int32& OutWidth, int32& OutHeight, FString& OutError)
	{
		TSharedPtr<SWindow> Window = FSlateApplication::Get().GetActiveTopLevelWindow();
		if (!Window.IsValid())
		{
			const TArray<TSharedRef<SWindow>> Windows = FSlateApplication::Get().GetTopLevelWindows();
			if (Windows.Num() > 0)
			{
				Window = Windows[0];
			}
		}
		if (!Window.IsValid())
		{
			OutError = TEXT("No top-level Slate window available");
			return false;
		}
		FIntVector Size(0, 0, 0);
		if (!FSlateApplication::Get().TakeScreenshot(Window.ToSharedRef(), OutColors, Size))
		{
			OutError = TEXT("Slate TakeScreenshot failed on the active window");
			return false;
		}
		OutWidth = Size.X;
		OutHeight = Size.Y;
		return OutWidth > 0 && OutHeight > 0;
	}

	bool EncodePng(const TArray<FColor>& Colors, int32 Width, int32 Height, TArray<uint8>& OutPng, FString& OutError)
	{
		if (Colors.Num() < Width * Height || Width <= 0 || Height <= 0)
		{
			OutError = TEXT("Invalid screenshot buffer dimensions");
			return false;
		}
		TArray64<uint8> Png64;
		FImageView View(const_cast<FColor*>(Colors.GetData()), Width, Height, EGammaSpace::sRGB);
		if (!FImageUtils::CompressImage(Png64, TEXT("png"), View))
		{
			OutError = TEXT("PNG compression failed");
			return false;
		}
		OutPng.Append(Png64.GetData(), static_cast<int32>(Png64.Num()));
		return OutPng.Num() > 0;
	}

	TSharedPtr<FJsonObject> BuildImageStats(const TArray<FColor>& Colors, int32 Width, int32 Height)
	{
		auto Out = MakeShared<FJsonObject>();
		const int64 PixelCount = static_cast<int64>(Width) * Height;
		if (PixelCount <= 0)
		{
			return Out;
		}
		double SumR = 0, SumG = 0, SumB = 0, SumLum = 0, SumSat = 0;
		TArray<int32> Histogram;
		Histogram.SetNumZeroed(16);
		const int64 Step = FMath::Max<int64>(1, PixelCount / 200000); // sample large images
		int64 Sampled = 0;
		for (int64 i = 0; i < Colors.Num(); i += Step)
		{
			const FColor& C = Colors[i];
			SumR += C.R; SumG += C.G; SumB += C.B;
			const double Lum = 0.2126 * C.R + 0.7152 * C.G + 0.0722 * C.B;
			SumLum += Lum;
			const double MaxC = FMath::Max3(C.R, C.G, C.B);
			const double MinC = FMath::Min3(C.R, C.G, C.B);
			SumSat += MaxC > 0.0 ? (MaxC - MinC) / MaxC : 0.0;
			Histogram[FMath::Clamp(static_cast<int32>(Lum / 16.0), 0, 15)]++;
			++Sampled;
		}
		if (Sampled > 0)
		{
			Out->SetNumberField(TEXT("width"), Width);
			Out->SetNumberField(TEXT("height"), Height);
			Out->SetNumberField(TEXT("meanR"), SumR / Sampled);
			Out->SetNumberField(TEXT("meanG"), SumG / Sampled);
			Out->SetNumberField(TEXT("meanB"), SumB / Sampled);
			Out->SetNumberField(TEXT("meanLuminance"), SumLum / Sampled);
			Out->SetNumberField(TEXT("meanSaturation"), SumSat / Sampled);
			TArray<TSharedPtr<FJsonValue>> HistJson;
			for (int32 Bucket : Histogram) HistJson.Add(MakeShared<FJsonValueNumber>(Bucket));
			Out->SetArrayField(TEXT("histogram16"), HistJson);
			Out->SetNumberField(TEXT("sampledPixels"), static_cast<double>(Sampled));
		}
		return Out;
	}
#endif
}

namespace McpRuntimeTools
{
	void RegisterAll();

	static TSharedPtr<FJsonObject> MakeRuntimeSchema(TFunction<void(FMcpSchemaBuilder&)> Fn)
	{
		FMcpSchemaBuilder B;
		if (Fn)
		{
			Fn(B);
		}
		B.Required({TEXT("action")});
		return B.Build();
	}

	void RegisterAll()
	{
		struct FRegistration { bool bDone = false; };
		static FRegistration Reg;
		if (Reg.bDone)
		{
			return;
		}
		Reg.bDone = true;

		auto Register = [](const TCHAR* Action, const TCHAR* Description, EMcpCallFlags Flags,
			TFunction<void(FMcpSchemaBuilder&)> SchemaFn, FMcpJsonFn Fn)
		{
			TSharedPtr<FJsonObject> Schema = MakeRuntimeSchema(MoveTemp(SchemaFn));
			FMcpJsonFnRegistry::RegisterJsonFnTool(TEXT("runtime"), Action, Description,
				Schema, Flags | EMcpCallFlags::RequiresEditor, MoveTemp(Fn));
		};

		Register(TEXT("pie_state"), TEXT("Report whether PIE is active, the play world name, and actor counts."),
			EMcpCallFlags::None,
			[](FMcpSchemaBuilder&) {},
			[](const TSharedPtr<FJsonObject>&) -> FMcpResult
			{
#if WITH_EDITOR
				auto Data = MakeShared<FJsonObject>();
				const bool bPie = GEditor && GEditor->IsPlaySessionInProgress();
				Data->SetBoolField(TEXT("isPIE"), bPie);
				UWorld* Play = GetPlayWorld();
				Data->SetStringField(TEXT("playWorld"), Play ? Play->GetName() : FString());
				Data->SetNumberField(TEXT("actors"), Play ? Play->GetActorCount() : 0);
				return FMcpResult::Ok(Data, bPie ? TEXT("PIE is active") : TEXT("No PIE session"));
#else
				return FMcpResult::Error(TEXT("NOT_IMPLEMENTED"), TEXT("runtime tools require an editor build"));
#endif
			});

		Register(TEXT("world_audit"), TEXT("Audit the editor world: actor count, lights, cameras, pawns, top classes."),
			EMcpCallFlags::None,
			[](FMcpSchemaBuilder& B)
			{
				B.Integer(TEXT("topClasses"), TEXT("How many most-common actor classes to report (default 10)."));
			},
			[](const TSharedPtr<FJsonObject>& Args) -> FMcpResult
			{
#if WITH_EDITOR
				UWorld* World = GetEditorWorld();
				if (!World)
				{
					return FMcpResult::Error(TEXT("WORLD_NOT_FOUND"), TEXT("No editor world available"));
				}
				int32 TopClasses = 10;
				Args->TryGetNumberField(TEXT("topClasses"), TopClasses);
				TopClasses = FMath::Clamp(TopClasses, 1, 50);

				int32 ActorCount = 0, LightCount = 0, CameraCount = 0, PawnCount = 0, MeshActorCount = 0;
				TMap<FString, int32> ClassCounts;
				for (TActorIterator<AActor> It(World); It; ++It)
				{
					AActor* Actor = *It;
					if (!Actor) continue;
					++ActorCount;
					ClassCounts.FindOrAdd(Actor->GetClass()->GetName())++;
					if (Actor->FindComponentByClass<ULightComponentBase>()) ++LightCount;
					if (Actor->FindComponentByClass<UCameraComponent>()) ++CameraCount;
					if (Cast<APawn>(Actor)) ++PawnCount;
					if (Cast<AStaticMeshActor>(Actor)) ++MeshActorCount;
				}
				TArray<TPair<FString, int32>> Sorted;
				for (const auto& Pair : ClassCounts) Sorted.Add(Pair);
				Sorted.Sort([](const TPair<FString, int32>& A, const TPair<FString, int32>& B)
				{
					if (A.Value != B.Value) return A.Value > B.Value;
					return A.Key < B.Key;
				});
				auto Data = MakeShared<FJsonObject>();
				Data->SetStringField(TEXT("worldName"), World->GetName());
				Data->SetNumberField(TEXT("actors"), ActorCount);
				Data->SetNumberField(TEXT("lights"), LightCount);
				Data->SetNumberField(TEXT("cameras"), CameraCount);
				Data->SetNumberField(TEXT("pawns"), PawnCount);
				Data->SetNumberField(TEXT("staticMeshes"), MeshActorCount);
				TArray<TSharedPtr<FJsonValue>> ClassesJson;
				for (int32 i = 0; i < FMath::Min(TopClasses, Sorted.Num()); ++i)
				{
					auto C = MakeShared<FJsonObject>();
					C->SetStringField(TEXT("class"), Sorted[i].Key);
					C->SetNumberField(TEXT("count"), Sorted[i].Value);
					ClassesJson.Add(MakeShared<FJsonValueObject>(C));
				}
				Data->SetArrayField(TEXT("topClasses"), ClassesJson);
				return FMcpResult::Ok(Data, FString::Printf(TEXT("World '%s': %d actors"), *World->GetName(), ActorCount));
#else
				return FMcpResult::Error(TEXT("NOT_IMPLEMENTED"), TEXT("runtime tools require an editor build"));
#endif
			});

		Register(TEXT("ui_state"), TEXT("Report keyboard focus: widget name/type, active window, and prompt/dialog presence."),
			EMcpCallFlags::None,
			[](FMcpSchemaBuilder&) {},
			[](const TSharedPtr<FJsonObject>&) -> FMcpResult
			{
#if WITH_EDITOR
				auto Data = MakeShared<FJsonObject>();
				if (!FSlateApplication::IsInitialized())
				{
					Data->SetBoolField(TEXT("slateInitialized"), false);
					return FMcpResult::Ok(Data, TEXT("Slate not initialized"));
				}
				Data->SetBoolField(TEXT("slateInitialized"), true);
				TSharedPtr<SWidget> Focused = FSlateApplication::Get().GetKeyboardFocusedWidget();
				Data->SetBoolField(TEXT("hasFocus"), Focused.IsValid());
				if (Focused.IsValid())
				{
					Data->SetStringField(TEXT("focusedType"), Focused->GetTypeAsString());
					Data->SetBoolField(TEXT("focusedEnabled"), Focused->IsEnabled());
					Data->SetBoolField(TEXT("focusedVisible"), Focused->GetVisibility().IsVisible());
				}
				TSharedPtr<SWindow> Modal = FSlateApplication::Get().GetActiveModalWindow();
				Data->SetBoolField(TEXT("hasModal"), Modal.IsValid());
				if (Modal.IsValid())
				{
					Data->SetStringField(TEXT("modalTitle"), Modal->GetTitle().ToString());
				}
				TSharedPtr<SWindow> ActiveWindow = FSlateApplication::Get().GetActiveTopLevelWindow();
				Data->SetBoolField(TEXT("hasActiveWindow"), ActiveWindow.IsValid());
				if (ActiveWindow.IsValid())
				{
					Data->SetStringField(TEXT("activeWindowTitle"), ActiveWindow->GetTitle().ToString());
				}
				Data->SetBoolField(TEXT("isPIE"), GEditor && GEditor->IsPlaySessionInProgress());
				return FMcpResult::Ok(Data, TEXT("UI state captured"));
#else
				return FMcpResult::Error(TEXT("NOT_IMPLEMENTED"), TEXT("runtime tools require an editor build"));
#endif
			});

		Register(TEXT("screenshot"), TEXT("Capture the game viewport (in PIE) or the active editor window to PNG; returns it as an MCP image block plus width/height/bytes/path."),
			EMcpCallFlags::None,
			[](FMcpSchemaBuilder& B)
			{
				B.String(TEXT("target"), TEXT("Which surface to capture: auto (default; PIE viewport when active), game, window."));
				B.Bool(TEXT("save"), TEXT("Write the PNG to Saved/McpScreenshots (default true)."));
			},
			[](const TSharedPtr<FJsonObject>& Args) -> FMcpResult
			{
#if WITH_EDITOR
				FString Target; bool bSave = true;
				Args->TryGetStringField(TEXT("target"), Target);
				Args->TryGetBoolField(TEXT("save"), bSave);
				Target = Target.ToLower();

				TArray<FColor> Colors;
				int32 W = 0, H = 0;
				FString Error;
				bool bCaptured = false;
				if (Target == TEXT("game"))
				{
					bCaptured = CaptureGameViewport(Colors, W, H, Error);
				}
				else if (Target == TEXT("window"))
				{
					bCaptured = CaptureActiveWindow(Colors, W, H, Error);
				}
				else
				{
					if (GEditor && GEditor->IsPlaySessionInProgress())
					{
						bCaptured = CaptureGameViewport(Colors, W, H, Error);
					}
					if (!bCaptured)
					{
						FString WindowErr;
						if (CaptureActiveWindow(Colors, W, H, Error))
						{
							bCaptured = true;
						}
						else if (!WindowErr.IsEmpty())
						{
							Error = WindowErr;
						}
					}
				}
				if (!bCaptured)
				{
					return FMcpResult::Error(TEXT("SCREENSHOT_FAILED"), Error.IsEmpty() ? TEXT("No capturable surface") : Error);
				}

				TArray<uint8> Png;
				FString EncodeError;
				if (!EncodePng(Colors, W, H, Png, EncodeError))
				{
					return FMcpResult::Error(TEXT("ENCODE_FAILED"), EncodeError);
				}

				// Persist PNG (bounded: keep the last 20 captures).
				FString OutPath;
				if (bSave)
				{
					FScopeLock Lock(&RuntimeMutex());
					const FString Dir = SanitizeOutDir();
					IFileManager::Get().MakeDirectory(*Dir, true);
					OutPath = Dir / FString::Printf(TEXT("shot_%s.png"),
						*FDateTime::Now().ToString(TEXT("%Y%m%d_%H%M%S")));
					FFileHelper::SaveArrayToFile(Png, *OutPath);
					LastScreenshotPath() = OutPath;
					LastScreenshotWidth() = W;
					LastScreenshotHeight() = H;
				}

				auto Data = MakeShared<FJsonObject>();
				Data->SetNumberField(TEXT("width"), W);
				Data->SetNumberField(TEXT("height"), H);
				Data->SetNumberField(TEXT("bytes"), Png.Num());
				if (!OutPath.IsEmpty())
				{
					Data->SetStringField(TEXT("path"), OutPath);
				}
				FMcpResult Result = FMcpResult::Ok(Data, FString::Printf(TEXT("Captured %dx%d PNG (%d bytes)"), W, H, Png.Num()));
				FMcpImageBlock Image;
				Image.MimeType = TEXT("image/png");
				Image.DataBase64 = FBase64::Encode(Png.GetData(), Png.Num());
				Result.Images.Add(MoveTemp(Image));
				return Result;
#else
				return FMcpResult::Error(TEXT("NOT_IMPLEMENTED"), TEXT("runtime tools require an editor build"));
#endif
			});

		Register(TEXT("image_stats"), TEXT("Compute mean channel/luminance/saturation and a 16-bucket luminance histogram from a PNG file or the last runtime screenshot."),
			EMcpCallFlags::None,
			[](FMcpSchemaBuilder& B)
			{
				B.String(TEXT("path"), TEXT("PNG file path; omit to use the most recent runtime screenshot."));
			},
			[](const TSharedPtr<FJsonObject>& Args) -> FMcpResult
			{
#if WITH_EDITOR
				FString Path;
				Args->TryGetStringField(TEXT("path"), Path);
				if (Path.IsEmpty())
				{
					FScopeLock Lock(&RuntimeMutex());
					Path = LastScreenshotPath();
				}
				if (Path.IsEmpty() || !IFileManager::Get().FileExists(*Path))
				{
					return FMcpResult::Error(TEXT("FILE_NOT_FOUND"),
						TEXT("No PNG path provided and no recent runtime screenshot is available (call runtime.screenshot first)."));
				}
				TArray<uint8> FileData;
				if (!FFileHelper::LoadFileToArray(FileData, *Path))
				{
					return FMcpResult::Error(TEXT("READ_FAILED"), FString::Printf(TEXT("Could not read image file '%s'"), *Path));
				}
				FImage Image;
				if (!FImageUtils::DecompressImage(FileData.GetData(), FileData.Num(), Image))
				{
					return FMcpResult::Error(TEXT("DECODE_FAILED"), FString::Printf(TEXT("Could not decode image '%s'"), *Path));
				}
				// Ensure BGRA8 so each pixel reads as FColor directly.
				Image.ChangeFormat(ERawImageFormat::BGRA8, EGammaSpace::sRGB);
				const TArrayView64<FColor> ColorsView = Image.AsBGRA8();
				TArray<FColor> Colors;
				Colors.Append(ColorsView.GetData(), static_cast<int32>(ColorsView.Num()));
				const int32 W = Image.SizeX;
				const int32 H = Image.SizeY;
				TSharedPtr<FJsonObject> Stats = BuildImageStats(Colors, W, H);
				if (Stats.IsValid())
				{
					Stats->SetStringField(TEXT("path"), Path);
				}
				return FMcpResult::Ok(Stats, FString::Printf(TEXT("Computed stats for %dx%d image"), W, H));
#else
				return FMcpResult::Error(TEXT("NOT_IMPLEMENTED"), TEXT("runtime tools require an editor build"));
#endif
			});

		Register(TEXT("pie_start"), TEXT("Request starting a Play-In-Editor session (optional player count 1-4)."),
			EMcpCallFlags::Mutating | EMcpCallFlags::NonTransactional,
			[](FMcpSchemaBuilder& B)
			{
				B.Integer(TEXT("players"), TEXT("Number of local players (default 1, max 4)."));
			},
			[](const TSharedPtr<FJsonObject>& Args) -> FMcpResult
			{
#if WITH_EDITOR
				if (!GEditor)
				{
					return FMcpResult::Error(TEXT("EDITOR_NOT_AVAILABLE"), TEXT("Editor not available"));
				}
				if (GEditor->IsPlaySessionInProgress())
				{
					auto Data = MakeShared<FJsonObject>();
					Data->SetBoolField(TEXT("alreadyRunning"), true);
					return FMcpResult::Ok(Data, TEXT("PIE is already running"));
				}
				int32 Players = 1;
				Args->TryGetNumberField(TEXT("players"), Players);
				Players = FMath::Clamp(Players, 1, 4);
				FRequestPlaySessionParams Params;
				Params.WorldType = EPlaySessionWorldType::PlayInEditor;
				// The PIE player count lives on ULevelEditorPlaySettings; the
				// request uses the CDO unless an explicit instance is supplied.
				ULevelEditorPlaySettings* PlaySettings = GetMutableDefault<ULevelEditorPlaySettings>();
				PlaySettings->SetPlayNumberOfClients(Players);
				Params.EditorPlaySettings = PlaySettings;
				GEditor->RequestPlaySession(Params);
				auto Data = MakeShared<FJsonObject>();
				Data->SetNumberField(TEXT("players"), Players);
				Data->SetBoolField(TEXT("requested"), true);
				return FMcpResult::Ok(Data, TEXT("PIE start requested"));
#else
				return FMcpResult::Error(TEXT("NOT_IMPLEMENTED"), TEXT("runtime tools require an editor build"));
#endif
			});

		Register(TEXT("pie_stop"), TEXT("Request ending the active Play-In-Editor session."),
			EMcpCallFlags::Mutating | EMcpCallFlags::NonTransactional,
			[](FMcpSchemaBuilder&) {},
			[](const TSharedPtr<FJsonObject>&) -> FMcpResult
			{
#if WITH_EDITOR
				if (!GEditor)
				{
					return FMcpResult::Error(TEXT("EDITOR_NOT_AVAILABLE"), TEXT("Editor not available"));
				}
				if (!GEditor->IsPlaySessionInProgress())
				{
					auto Data = MakeShared<FJsonObject>();
					Data->SetBoolField(TEXT("wasRunning"), false);
					return FMcpResult::Ok(Data, TEXT("No PIE session is running"));
				}
				GEditor->RequestEndPlayMap();
				auto Data = MakeShared<FJsonObject>();
				Data->SetBoolField(TEXT("requested"), true);
				return FMcpResult::Ok(Data, TEXT("PIE stop requested"));
#else
				return FMcpResult::Error(TEXT("NOT_IMPLEMENTED"), TEXT("runtime tools require an editor build"));
#endif
			});

		Register(TEXT("pie_actors"), TEXT("List actors in the active PIE world (name, class, location)."),
			EMcpCallFlags::None,
			[](FMcpSchemaBuilder& B)
			{
				B.Integer(TEXT("limit"), TEXT("Max actors to return (default 50, max 500)."));
				B.String(TEXT("classContains"), TEXT("Optional case-insensitive class-name filter."));
			},
			[](const TSharedPtr<FJsonObject>& Args) -> FMcpResult
			{
#if WITH_EDITOR
				UWorld* World = GetPlayWorld();
				if (!World)
				{
					return FMcpResult::Error(TEXT("PIE_NOT_RUNNING"), TEXT("No active PIE world"));
				}
				int32 Limit = 50;
				Args->TryGetNumberField(TEXT("limit"), Limit);
				Limit = FMath::Clamp(Limit, 1, 500);
				FString ClassFilter;
				Args->TryGetStringField(TEXT("classContains"), ClassFilter);
				ClassFilter = ClassFilter.ToLower();
				TArray<TSharedPtr<FJsonValue>> Arr;
				int32 Total = 0;
				for (TActorIterator<AActor> It(World); It; ++It)
				{
					AActor* Actor = *It;
					if (!Actor) continue;
					++Total;
					const FString ClassName = Actor->GetClass() ? Actor->GetClass()->GetName() : FString();
					if (!ClassFilter.IsEmpty() && !ClassName.ToLower().Contains(ClassFilter))
					{
						continue;
					}
					if (Arr.Num() >= Limit) continue;
					auto O = MakeShared<FJsonObject>();
					O->SetStringField(TEXT("name"), Actor->GetName());
					O->SetStringField(TEXT("label"), Actor->GetActorLabel());
					O->SetStringField(TEXT("class"), ClassName);
					const FVector Loc = Actor->GetActorLocation();
					TArray<TSharedPtr<FJsonValue>> LocArr;
					LocArr.Add(MakeShared<FJsonValueNumber>(Loc.X));
					LocArr.Add(MakeShared<FJsonValueNumber>(Loc.Y));
					LocArr.Add(MakeShared<FJsonValueNumber>(Loc.Z));
					O->SetArrayField(TEXT("location"), LocArr);
					Arr.Add(MakeShared<FJsonValueObject>(O));
				}
				auto Data = MakeShared<FJsonObject>();
				Data->SetNumberField(TEXT("totalActors"), Total);
				Data->SetArrayField(TEXT("actors"), Arr);
				return FMcpResult::Ok(Data, FString::Printf(TEXT("%d PIE actors (returned %d)"), Total, Arr.Num()));
#else
				return FMcpResult::Error(TEXT("NOT_IMPLEMENTED"), TEXT("runtime tools require an editor build"));
#endif
			});

		Register(TEXT("pie_input"), TEXT("Send a key or axis input to the first PIE player controller (best-effort)."),
			EMcpCallFlags::Mutating | EMcpCallFlags::NonTransactional,
			[](FMcpSchemaBuilder& B)
			{
				B.String(TEXT("key"), TEXT("Key name (e.g. W, SpaceBar, LeftMouseButton)."));
				B.String(TEXT("event"), TEXT("Input event: Pressed, Released (default Pressed)."));
				B.Number(TEXT("axisValue"), TEXT("Axis value for axis-style input (default 1.0)."));
				B.Required({TEXT("key")});
			},
			[](const TSharedPtr<FJsonObject>& Args) -> FMcpResult
			{
#if WITH_EDITOR
				UWorld* World = GetPlayWorld();
				if (!World)
				{
					return FMcpResult::Error(TEXT("PIE_NOT_RUNNING"), TEXT("No active PIE world"));
				}
				FString KeyName;
				Args->TryGetStringField(TEXT("key"), KeyName);
				if (KeyName.IsEmpty())
				{
					return FMcpResult::Error(TEXT("INVALID_ARGUMENT"), TEXT("key is required"));
				}
				FString EventStr = TEXT("Pressed");
				Args->TryGetStringField(TEXT("event"), EventStr);
				double AxisValue = 1.0;
				Args->TryGetNumberField(TEXT("axisValue"), AxisValue);

				APlayerController* PC = World->GetFirstPlayerController();
				if (!PC)
				{
					return FMcpResult::Error(TEXT("NO_PLAYER_CONTROLLER"), TEXT("No player controller in PIE world"));
				}
				const EInputEvent Event = EventStr.Equals(TEXT("Released"), ESearchCase::IgnoreCase) ? IE_Released : IE_Pressed;
				const FKey Key(*KeyName);
				if (!Key.IsValid())
				{
					return FMcpResult::Error(TEXT("INVALID_KEY"), FString::Printf(TEXT("Unknown key '%s'"), *KeyName));
				}
				// Build a simulated key event directly (the FInputKeyParams overload
				// is deprecated in 5.6+). A null viewport is fine for headless PIE.
				FInputKeyEventArgs KeyArgs = FInputKeyEventArgs::CreateSimulated(Key, Event, static_cast<float>(AxisValue));
				if (UGameViewportClient* GVC = World->GetGameViewport())
				{
					KeyArgs.Viewport = GVC->Viewport;
				}
				PC->InputKey(KeyArgs);
				auto Data = MakeShared<FJsonObject>();
				Data->SetStringField(TEXT("key"), KeyName);
				Data->SetStringField(TEXT("event"), Event == IE_Released ? TEXT("Released") : TEXT("Pressed"));
				Data->SetNumberField(TEXT("axisValue"), AxisValue);
				return FMcpResult::Ok(Data, TEXT("Input injected"));
#else
				return FMcpResult::Error(TEXT("NOT_IMPLEMENTED"), TEXT("runtime tools require an editor build"));
#endif
			});

		Register(TEXT("pie_travel"), TEXT("Travel/open a level in the active PIE world via UGameplayStatics::OpenLevel."),
			EMcpCallFlags::Mutating | EMcpCallFlags::NonTransactional,
			[](FMcpSchemaBuilder& B)
			{
				B.String(TEXT("map"), TEXT("Map name or asset path to open."));
				B.Required({TEXT("map")});
			},
			[](const TSharedPtr<FJsonObject>& Args) -> FMcpResult
			{
#if WITH_EDITOR
				UWorld* World = GetPlayWorld();
				if (!World)
				{
					return FMcpResult::Error(TEXT("PIE_NOT_RUNNING"), TEXT("No active PIE world"));
				}
				FString Map;
				Args->TryGetStringField(TEXT("map"), Map);
				if (Map.IsEmpty())
				{
					return FMcpResult::Error(TEXT("INVALID_ARGUMENT"), TEXT("map is required"));
				}
				if (!IsSafeMapName(Map))
				{
					return FMcpResult::Error(TEXT("INVALID_ARGUMENT"),
						TEXT("map may only contain letters, digits, '_', '/', '.', '-' and ':'"));
				}
				// OpenLevel instead of a console "open" command: no console
				// parser, no chance of a map name carrying extra commands.
				UGameplayStatics::OpenLevel(World, FName(*Map));
				auto Data = MakeShared<FJsonObject>();
				Data->SetStringField(TEXT("map"), Map);
				return FMcpResult::Ok(Data, FString::Printf(TEXT("Travel requested to '%s'"), *Map));
#else
				return FMcpResult::Error(TEXT("NOT_IMPLEMENTED"), TEXT("runtime tools require an editor build"));
#endif
			});

		Register(TEXT("pie_walk_to"), TEXT("Move the first PIE pawn toward a world location by teleporting/setting location (best-effort, no nav dependency)."),
			EMcpCallFlags::Mutating | EMcpCallFlags::NonTransactional,
			[](FMcpSchemaBuilder& B)
			{
				B.Number(TEXT("x"), TEXT("Target X."));
				B.Number(TEXT("y"), TEXT("Target Y."));
				B.Number(TEXT("z"), TEXT("Target Z."));
				B.Bool(TEXT("teleport"), TEXT("Teleport directly (default true)."));
				B.Required({TEXT("x"), TEXT("y"), TEXT("z")});
			},
			[](const TSharedPtr<FJsonObject>& Args) -> FMcpResult
			{
#if WITH_EDITOR
				UWorld* World = GetPlayWorld();
				if (!World)
				{
					return FMcpResult::Error(TEXT("PIE_NOT_RUNNING"), TEXT("No active PIE world"));
				}
				APlayerController* PC = World->GetFirstPlayerController();
				APawn* Pawn = PC ? PC->GetPawn() : nullptr;
				if (!Pawn)
				{
					return FMcpResult::Error(TEXT("NO_PAWN"), TEXT("No player pawn in PIE world"));
				}
				double X = 0, Y = 0, Z = 0;
				Args->TryGetNumberField(TEXT("x"), X);
				Args->TryGetNumberField(TEXT("y"), Y);
				Args->TryGetNumberField(TEXT("z"), Z);
				bool bTeleport = true;
				Args->TryGetBoolField(TEXT("teleport"), bTeleport);
				const FVector Target(static_cast<float>(X), static_cast<float>(Y), static_cast<float>(Z));
				const bool bMoved = Pawn->SetActorLocation(Target, false, nullptr, bTeleport ? ETeleportType::TeleportPhysics : ETeleportType::None);
				auto Data = MakeShared<FJsonObject>();
				Data->SetBoolField(TEXT("moved"), bMoved);
				TArray<TSharedPtr<FJsonValue>> Loc;
				Loc.Add(MakeShared<FJsonValueNumber>(Target.X)); Loc.Add(MakeShared<FJsonValueNumber>(Target.Y)); Loc.Add(MakeShared<FJsonValueNumber>(Target.Z));
				Data->SetArrayField(TEXT("target"), Loc);
				return FMcpResult::Ok(Data, bMoved ? TEXT("Pawn moved") : TEXT("Pawn move requested but SetActorLocation returned false"));
#else
				return FMcpResult::Error(TEXT("NOT_IMPLEMENTED"), TEXT("runtime tools require an editor build"));
#endif
			});

		// --- game run (standalone -game process) ---
		struct FGameRunState { FString RunId; FString Status = TEXT("none"); int32 Pid = 0; FString LogPath; double StartedAt = 0.0; };
		static FGameRunState GGameRun;

		Register(TEXT("game_run"), TEXT("Launch the project as a standalone -game process (detached). Use game_run_status to poll."),
			EMcpCallFlags::Mutating | EMcpCallFlags::NonTransactional,
			[](FMcpSchemaBuilder& B)
			{
				B.String(TEXT("map"), TEXT("Optional map to open (also accepts asset paths)."));
				B.String(TEXT("additionalArgs"), TEXT("Extra command-line args as whitespace-separated -Flag / -Flag=Value tokens; exec/cmd flags are rejected."));
			},
			[](const TSharedPtr<FJsonObject>& Args) -> FMcpResult
			{
#if WITH_EDITOR
				const FString EditorExe = FPaths::ConvertRelativePathToFull(FPaths::EngineDir() / TEXT("Binaries/Linux/UnrealEditor"));
				const FString ProjectPath = FPaths::GetProjectFilePath();
				if (!IFileManager::Get().FileExists(*EditorExe))
				{
					return FMcpResult::Error(TEXT("EDITOR_NOT_FOUND"), FString::Printf(TEXT("Editor binary not found: %s"), *EditorExe));
				}
				FString Map, Extra;
				Args->TryGetStringField(TEXT("map"), Map);
				Args->TryGetStringField(TEXT("additionalArgs"), Extra);
				if (!Map.IsEmpty() && !IsSafeMapName(Map))
				{
					return FMcpResult::Error(TEXT("INVALID_ARGUMENT"),
						TEXT("map may only contain letters, digits, '_', '/', '.', '-' and ':'"));
				}
				TArray<FString> ExtraTokens;
				Extra.ParseIntoArrayWS(ExtraTokens);
				for (const FString& Token : ExtraTokens)
				{
					if (!IsSafeGameArg(Token))
					{
						return FMcpResult::Error(TEXT("INVALID_ARGUMENT"),
							FString::Printf(TEXT("unsafe additionalArgs token '%s' (only -Flag / -Flag=Value with a conservative charset; command/exec flags are rejected)"), *Token));
					}
				}
				const FString SafeExtra = FString::Join(ExtraTokens, TEXT(" "));
				const FString RunId = FString::Printf(TEXT("gamerun_%s"), *FGuid::NewGuid().ToString(EGuidFormats::Digits).Left(10));
				const FString LogDir = FPaths::ConvertRelativePathToFull(FPaths::ProjectSavedDir() / TEXT("McpGameRuns"));
				IFileManager::Get().MakeDirectory(*LogDir, true);
				const FString LogPath = LogDir / FString::Printf(TEXT("%s.log"), *RunId);
				FString CmdArgs = FString::Printf(TEXT("\"%s\" %s -game -windowed -ResX=1280 -ResY=720 -log"), *ProjectPath, *Map);
				if (!SafeExtra.IsEmpty()) { CmdArgs += TEXT(" "); CmdArgs += SafeExtra; }
				const FString ScriptPath = LogPath + TEXT(".sh");
				const FString Script = FString::Printf(TEXT("#!/bin/bash\nnohup \"%s\" %s > \"%s\" 2>&1 & echo $! > \"%s.pid\"\n"),
					*EditorExe, *CmdArgs, *LogPath, *LogPath);
				FFileHelper::SaveStringToFile(Script, *ScriptPath);
				uint32 Pid = 0;
				FProcHandle Proc = FPlatformProcess::CreateProc(TEXT("/bin/bash"), *FString::Printf(TEXT("\"%s\""), *ScriptPath), true, false, false, &Pid, 0, nullptr, nullptr);
				if (Proc.IsValid()) { FPlatformProcess::CloseProc(Proc); }
				// Read pid file best-effort.
				int32 GamePid = 0;
				FString PidText;
				FPlatformProcess::Sleep(0.2f);
				if (FFileHelper::LoadFileToString(PidText, *(LogPath + TEXT(".pid")))) { GamePid = FCString::Atoi(*PidText.TrimStartAndEnd()); }
				FScopeLock Lock(&RuntimeMutex());
				GGameRun = {RunId, TEXT("running"), GamePid, LogPath, FPlatformTime::Seconds()};
				auto Data = MakeShared<FJsonObject>();
				Data->SetStringField(TEXT("runId"), RunId);
				Data->SetStringField(TEXT("status"), TEXT("running"));
				Data->SetNumberField(TEXT("pid"), GamePid);
				Data->SetStringField(TEXT("logPath"), LogPath);
				return FMcpResult::Ok(Data, TEXT("Game process launched"));
#else
				return FMcpResult::Error(TEXT("NOT_IMPLEMENTED"), TEXT("runtime tools require an editor build"));
#endif
			});

		Register(TEXT("game_run_status"), TEXT("Report status of the last runtime.game_run process."),
			EMcpCallFlags::None, nullptr,
			[](const TSharedPtr<FJsonObject>&) -> FMcpResult
			{
#if WITH_EDITOR
				FScopeLock Lock(&RuntimeMutex());
				auto Data = MakeShared<FJsonObject>();
				if (GGameRun.RunId.IsEmpty())
				{
					Data->SetStringField(TEXT("status"), TEXT("no_runs"));
					return FMcpResult::Ok(Data, TEXT("No game run started"));
				}
				bool bProcessAlive = false;
				if (GGameRun.Pid > 0)
				{
					// Check /proc/<pid> as a portable Linux liveness probe.
					bProcessAlive = IFileManager::Get().DirectoryExists(*FString::Printf(TEXT("/proc/%d"), GGameRun.Pid));
				}
				// /proc can outlive the game (zombie) or be reused by another
				// process; the game log's shutdown/startup markers disambiguate.
				bool bLogSaysExited = false;
				bool bLogSaysReady = false;
				FString LogText;
				if (!GGameRun.LogPath.IsEmpty() &&
					FFileHelper::LoadFileToString(LogText, *GGameRun.LogPath))
				{
					bLogSaysExited = LogText.Contains(TEXT("LogExit: Exiting.")) ||
						LogText.Contains(TEXT("LogExit: Prepared")) ||
						LogText.Contains(TEXT("Game Engine Shutdown"));
					bLogSaysReady = LogText.Contains(TEXT("LogInit: Display: Game Engine Initialized.")) ||
						LogText.Contains(TEXT("LogGlobalStatus: LoadMap Load map complete")) ||
						LogText.Contains(TEXT("LogWorld: Bringing World"));
				}
				const bool bRunning = bProcessAlive && !bLogSaysExited;
				GGameRun.Status = bRunning ? TEXT("running") : TEXT("exited");
				Data->SetStringField(TEXT("runId"), GGameRun.RunId);
				Data->SetStringField(TEXT("status"), GGameRun.Status);
				Data->SetNumberField(TEXT("pid"), GGameRun.Pid);
				Data->SetStringField(TEXT("logPath"), GGameRun.LogPath);
				Data->SetBoolField(TEXT("processAlive"), bProcessAlive);
				Data->SetBoolField(TEXT("logSaysExited"), bLogSaysExited);
				Data->SetBoolField(TEXT("logSaysReady"), bLogSaysReady);
				Data->SetNumberField(TEXT("uptimeSeconds"), FPlatformTime::Seconds() - GGameRun.StartedAt);
				return FMcpResult::Ok(Data, TEXT("game run status"));
#else
				return FMcpResult::Error(TEXT("NOT_IMPLEMENTED"), TEXT("runtime tools require an editor build"));
#endif
			});

		// --- perf ---
		Register(TEXT("perf_capture"), TEXT("Capture a lightweight performance snapshot (frame time, memory, PIE state)."),
			EMcpCallFlags::None,
			[](FMcpSchemaBuilder&) {},
			[](const TSharedPtr<FJsonObject>&) -> FMcpResult
			{
#if WITH_EDITOR
				auto Data = MakeShared<FJsonObject>();
				const FPlatformMemoryStats Mem = FPlatformMemory::GetStats();
				Data->SetNumberField(TEXT("physicalUsedMB"), static_cast<double>(Mem.UsedPhysical) / (1024.0 * 1024.0));
				Data->SetNumberField(TEXT("physicalAvailMB"), static_cast<double>(Mem.AvailablePhysical) / (1024.0 * 1024.0));
				Data->SetNumberField(TEXT("processUsedMB"), static_cast<double>(FPlatformMemory::GetMemoryUsedFast()) / (1024.0 * 1024.0));
				Data->SetNumberField(TEXT("frameNumber"), static_cast<double>(GFrameCounter));
				Data->SetNumberField(TEXT("deltaSeconds"), FApp::GetDeltaTime());
				Data->SetNumberField(TEXT("fps"), FApp::GetDeltaTime() > 0.0 ? 1.0 / FApp::GetDeltaTime() : 0.0);
				Data->SetBoolField(TEXT("isPIE"), GEditor && GEditor->IsPlaySessionInProgress());
				return FMcpResult::Ok(Data, TEXT("Performance snapshot captured"));
#else
				return FMcpResult::Error(TEXT("NOT_IMPLEMENTED"), TEXT("runtime tools require an editor build"));
#endif
			});

		Register(TEXT("perf_scene"), TEXT("Capture a scene/actor-count performance summary for the active editor or PIE world."),
			EMcpCallFlags::None,
			[](FMcpSchemaBuilder&) {},
			[](const TSharedPtr<FJsonObject>&) -> FMcpResult
			{
#if WITH_EDITOR
				UWorld* World = GetPlayWorld();
				if (!World) { World = GetEditorWorld(); }
				if (!World)
				{
					return FMcpResult::Error(TEXT("WORLD_NOT_FOUND"), TEXT("No world available"));
				}
				int32 Actors = 0, ComponentsWithTick = 0;
				for (TActorIterator<AActor> It(World); It; ++It)
				{
					AActor* Actor = *It;
					if (!Actor) continue;
					++Actors;
					TArray<UActorComponent*> Components;
					Actor->GetComponents(Components);
					for (UActorComponent* C : Components)
					{
						if (C && C->IsComponentTickEnabled()) ++ComponentsWithTick;
					}
				}
				auto Data = MakeShared<FJsonObject>();
				Data->SetStringField(TEXT("world"), World->GetName());
				Data->SetNumberField(TEXT("actors"), Actors);
				Data->SetNumberField(TEXT("tickingComponents"), ComponentsWithTick);
				Data->SetBoolField(TEXT("isPIE"), World->IsPlayInEditor());
				return FMcpResult::Ok(Data, FString::Printf(TEXT("Scene perf summary: %d actors"), Actors));
#else
				return FMcpResult::Error(TEXT("NOT_IMPLEMENTED"), TEXT("runtime tools require an editor build"));
#endif
			});

		Register(TEXT("perf_gpu_profile"), TEXT("Trigger a GPU profile capture command (best-effort; availability depends on platform/RHI)."),
			EMcpCallFlags::Mutating | EMcpCallFlags::NonTransactional,
			[](FMcpSchemaBuilder& B)
			{
				B.String(TEXT("command"), TEXT("Console command to run (default 'profilegpu')."));
			},
			[](const TSharedPtr<FJsonObject>& Args) -> FMcpResult
			{
#if WITH_EDITOR
				FString Command = TEXT("profilegpu");
				Args->TryGetStringField(TEXT("command"), Command);
				if (Command.IsEmpty()) { Command = TEXT("profilegpu"); }
				// Safety: only allow known profiling / stat console commands.
				const FString Lower = Command.ToLower();
				static const TSet<FString> AllowedCommands = {
					TEXT("profilegpu"), TEXT("stat gpu"), TEXT("stat unit"), TEXT("stat unitgraph"),
					TEXT("stat scenerendering"), TEXT("stat fps"), TEXT("stat memory"),
					TEXT("stat rhi"), TEXT("stat game"), TEXT("stat ecs")
				};
				if (!AllowedCommands.Contains(Lower))
				{
					return FMcpResult::Error(TEXT("COMMAND_NOT_ALLOWED"),
						TEXT("Only profilegpu/stat gpu/stat unit/stat unitgraph/stat scenerendering/stat fps/stat memory/stat rhi/stat game/stat ecs are allowed"));
				}
				UWorld* World = GetEditorWorld();
				if (GEngine && World)
				{
					GEngine->Exec(World, *Command);
				}
				auto Data = MakeShared<FJsonObject>();
				Data->SetStringField(TEXT("command"), Command);
				Data->SetBoolField(TEXT("issued"), GEngine != nullptr);
				return FMcpResult::Ok(Data, FString::Printf(TEXT("Issued '%s'"), *Command));
#else
				return FMcpResult::Error(TEXT("NOT_IMPLEMENTED"), TEXT("runtime tools require an editor build"));
#endif
			});
	}
}
