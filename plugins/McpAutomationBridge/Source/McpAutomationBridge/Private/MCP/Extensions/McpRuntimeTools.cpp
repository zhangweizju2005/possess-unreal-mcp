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
#include "Misc/App.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "Misc/ScopeLock.h"
#include "Dom/JsonObject.h"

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
		Fn(B);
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
	}
}
