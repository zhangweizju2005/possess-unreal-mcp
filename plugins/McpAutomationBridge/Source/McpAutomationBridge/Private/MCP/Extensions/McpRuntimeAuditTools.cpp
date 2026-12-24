// McpRuntimeAuditTools.cpp — Enginewright/UEAgent-parity runtime verification
// actions added to the `runtime` JsonFn family:
//   ui_click            — click a UMG button (event or Slate press) in PIE/editor
//   ui_key              — send a Slate key event (tap/press/release) + optional focus
//   ui_input_audit      — audit legacy action/axis mappings for duplicates/unbound
//   widget_render       — render a Widget Blueprint to PNG (MCP image block)
//   text_overflow_audit — measure TextBlocks against their slot width
//   savegame_get/set    — inspect / rewrite a USaveGame slot (with readback)
//   level_audit         — hidden / idle / placeholder-mesh actors in a world
//   image_compare       — per-pixel difference between two PNG files

#include "MCP/Extensions/McpRuntimeAuditTools.h"
#include "MCP/Extensions/McpJsonFnAdapter.h"
#include "MCP/McpSchemaBuilder.h"
#include "McpAutomationBridgeSubsystem.h"

#include "Dom/JsonObject.h"
#include "Dom/JsonValue.h"
#include "HAL/FileManager.h"
#include "HAL/PlatformProcess.h"
#include "HAL/PlatformTime.h"
#include "JsonObjectConverter.h"
#include "Misc/App.h"
#include "Misc/Base64.h"
#include "Misc/DateTime.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "Misc/ScopeLock.h"
#include "Misc/WildcardString.h"
#include "Policies/CondensedJsonPrintPolicy.h"
#include "Serialization/JsonSerializer.h"
#include "Serialization/JsonWriter.h"
#include "UObject/UnrealType.h"
#include "UObject/UObjectIterator.h"

#if WITH_EDITOR
#include "AssetRegistry/AssetRegistryModule.h"
#include "Blueprint/UserWidget.h"
#include "Blueprint/WidgetTree.h"
#include "Components/Button.h"
#include "Components/PanelWidget.h"
#include "Components/SceneComponent.h"
#include "Components/StaticMeshComponent.h"
#include "Components/TextBlock.h"
#include "Editor.h"
#include "Engine/Engine.h"
#include "Engine/GameViewportClient.h"
#include "Engine/LocalPlayer.h"
#include "Engine/StaticMesh.h"
#include "Engine/StaticMeshActor.h"
#include "Engine/LevelStreaming.h"
#include "Engine/TextureRenderTarget2D.h"
#include "Engine/World.h"
#include "GameFramework/InputSettings.h"
#include "EngineUtils.h"
#include "Fonts/FontMeasure.h"
#include "Framework/Application/SlateApplication.h"
#include "Framework/Application/SlateUser.h"
#include "GameFramework/Actor.h"
#include "GameFramework/PlayerController.h"
#include "GameFramework/SaveGame.h"
#include "ImageCore.h"
#include "ImageUtils.h"
#include "Input/Events.h"
#include "InputCoreTypes.h"
#include "Kismet/GameplayStatics.h"
#include "Layout/Geometry.h"
#include "Misc/CommandLine.h"
#include "Rendering/SlateRenderer.h"
#include "RenderingThread.h"
#include "Slate/WidgetRenderer.h"
#include "Styling/SlateTypes.h"
#include "WidgetBlueprint.h"
#include "Widgets/Input/SButton.h"
#include "Widgets/SWindow.h"
#include "Widgets/SWidget.h"
#endif

DEFINE_LOG_CATEGORY_STATIC(LogMcpRuntimeAudit, Log, All);

namespace
{
#if WITH_EDITOR
	UWorld* AuditWorld()
	{
		if (GEditor && GEditor->PlayWorld)
		{
			return GEditor->PlayWorld;
		}
		return GEditor ? GEditor->GetEditorWorldContext().World() : nullptr;
	}

	FString NowStamp()
	{
		return FDateTime::Now().ToString(TEXT("%Y%m%d_%H%M%S"));
	}

	bool EncodePngLocal(const TArray<FColor>& Colors, int32 Width, int32 Height, TArray<uint8>& OutPng)
	{
		if (Width <= 0 || Height <= 0 || Colors.Num() < Width * Height)
		{
			return false;
		}
		TArray64<uint8> Png64;
		FImageView View(const_cast<FColor*>(Colors.GetData()), Width, Height, EGammaSpace::sRGB);
		if (!FImageUtils::CompressImage(Png64, TEXT("png"), View))
		{
			return false;
		}
		OutPng.Append(Png64.GetData(), static_cast<int32>(Png64.Num()));
		return OutPng.Num() > 0;
	}

	bool DecodePngFile(const FString& Path, TArray<FColor>& OutColors, int32& OutW, int32& OutH, FString& OutError)
	{
		if (Path.IsEmpty() || !IFileManager::Get().FileExists(*Path))
		{
			OutError = FString::Printf(TEXT("file not found: %s"), *Path);
			return false;
		}
		TArray<uint8> Data;
		if (!FFileHelper::LoadFileToArray(Data, *Path))
		{
			OutError = FString::Printf(TEXT("could not read: %s"), *Path);
			return false;
		}
		FImage Image;
		if (!FImageUtils::DecompressImage(Data.GetData(), Data.Num(), Image))
		{
			OutError = FString::Printf(TEXT("not a decodable image: %s"), *Path);
			return false;
		}
		Image.ChangeFormat(ERawImageFormat::BGRA8, EGammaSpace::sRGB);
		const TArrayView64<FColor> View = Image.AsBGRA8();
		OutColors.Reset();
		OutColors.Append(View.GetData(), static_cast<int32>(View.Num()));
		OutW = Image.SizeX;
		OutH = Image.SizeY;
		return OutW > 0 && OutH > 0;
	}

	/** Resolve a Widget Blueprint path (/Game/...) or a UserWidget class path/name. */
	UClass* ResolveUserWidgetClass(const FString& Path, FString& OutKind, FString& OutError)
	{
		if (Path.IsEmpty())
		{
			OutError = TEXT("path is required");
			return nullptr;
		}
		UClass* Cls = nullptr;
		if (Path.StartsWith(TEXT("/Game/")) || Path.StartsWith(TEXT("/Engine/")))
		{
			UWidgetBlueprint* WBP = Cast<UWidgetBlueprint>(StaticLoadObject(UWidgetBlueprint::StaticClass(), nullptr, *Path));
			if (!WBP && !Path.Contains(TEXT(".")))
			{
				WBP = Cast<UWidgetBlueprint>(StaticLoadObject(UWidgetBlueprint::StaticClass(), nullptr,
					*FString::Printf(TEXT("%s.%s"), *Path, *FPaths::GetBaseFilename(Path))));
			}
			if (WBP)
			{
				if (!WBP->GeneratedClass || WBP->Status == BS_Error)
				{
					OutError = FString::Printf(TEXT("Widget Blueprint '%s' does not compile"), *Path);
					return nullptr;
				}
				OutKind = TEXT("widgetBlueprint");
				return WBP->GeneratedClass;
			}
		}
		if (Path.StartsWith(TEXT("/Script/")))
		{
			Cls = StaticLoadClass(UUserWidget::StaticClass(), nullptr, *Path, nullptr, LOAD_NoWarn | LOAD_Quiet);
		}
		else if (!Path.Contains(TEXT(".")) && !Path.Contains(TEXT("/")))
		{
			Cls = FindFirstObject<UClass>(*Path, EFindFirstObjectOptions::None);
			if (!Cls)
			{
				Cls = StaticLoadClass(UUserWidget::StaticClass(), nullptr,
					*FString::Printf(TEXT("/Script/UMG.%s"), *Path), nullptr, LOAD_NoWarn | LOAD_Quiet);
			}
		}
		else
		{
			Cls = StaticLoadClass(UUserWidget::StaticClass(), nullptr, *Path, nullptr, LOAD_NoWarn | LOAD_Quiet);
		}
		if (!Cls)
		{
			OutError = FString::Printf(TEXT("widget asset/class not found: %s"), *Path);
			return nullptr;
		}
		if (!Cls->IsChildOf(UUserWidget::StaticClass()))
		{
			OutError = FString::Printf(TEXT("'%s' is not a UserWidget class"), *Path);
			return nullptr;
		}
		if (Cls->HasAnyClassFlags(CLASS_Abstract | CLASS_Deprecated | CLASS_NewerVersionExists))
		{
			OutError = FString::Printf(TEXT("'%s' is abstract or outdated; use a concrete subclass"), *Path);
			return nullptr;
		}
		OutKind = Cls->ClassGeneratedBy ? TEXT("blueprintClass") : TEXT("nativeClass");
		return Cls;
	}

	void CollectWidgetTextsRecursive(UWidget* W, TArray<FString>& Out, int32 Depth = 0)
	{
		if (!W || Depth > 12)
		{
			return;
		}
		if (UTextBlock* TB = Cast<UTextBlock>(W))
		{
			const FString S = TB->GetText().ToString();
			if (!S.IsEmpty())
			{
				Out.AddUnique(S);
			}
			return;
		}
		if (UPanelWidget* Panel = Cast<UPanelWidget>(W))
		{
			for (int32 i = 0; i < Panel->GetChildrenCount(); ++i)
			{
				CollectWidgetTextsRecursive(Panel->GetChildAt(i), Out, Depth + 1);
			}
		}
	}

	FString ButtonLabel(UButton* Button)
	{
		TArray<FString> Texts;
		if (Button)
		{
			CollectWidgetTextsRecursive(Button->GetContent(), Texts);
		}
		for (const FString& T : Texts)
		{
			for (const TCHAR C : T)
			{
				if (FChar::IsAlnum(C))
				{
					return T;
				}
			}
		}
		return Texts.Num() ? Texts[0] : FString();
	}

	/** All UMG buttons inside a UUserWidget's tree. */
	void CollectButtons(UUserWidget* Widget, TArray<UButton*>& Out)
	{
		if (!Widget || !Widget->WidgetTree)
		{
			return;
		}
		TArray<UWidget*> All;
		Widget->WidgetTree->GetAllWidgets(All);
		for (UWidget* W : All)
		{
			if (UButton* B = Cast<UButton>(W))
			{
				Out.AddUnique(B);
			}
		}
	}

	bool ParseSaveGameClass(const FString& Name, UClass*& OutClass)
	{
		OutClass = nullptr;
		if (Name.IsEmpty())
		{
			return false;
		}
		if (Name.Contains(TEXT(".")) || Name.StartsWith(TEXT("/")))
		{
			OutClass = StaticLoadClass(USaveGame::StaticClass(), nullptr, *Name, nullptr, LOAD_NoWarn | LOAD_Quiet);
			if (!OutClass)
			{
				OutClass = FindObject<UClass>(nullptr, *Name);
			}
		}
		if (!OutClass)
		{
			for (TObjectIterator<UClass> It; It; ++It)
			{
				UClass* C = *It;
				if (C && C->IsChildOf(USaveGame::StaticClass()) && C != USaveGame::StaticClass() &&
					C->GetName().Equals(Name, ESearchCase::IgnoreCase))
				{
					OutClass = C;
					break;
				}
			}
		}
		return OutClass != nullptr && OutClass->IsChildOf(USaveGame::StaticClass()) && OutClass != USaveGame::StaticClass();
	}

	bool SerializeSaveGame(USaveGame* Obj, const TArray<FString>* FieldFilter, TSharedPtr<FJsonObject>& OutValues, FString& OutError)
	{
		OutValues = MakeShared<FJsonObject>();
		if (!Obj)
		{
			OutError = TEXT("null savegame object");
			return false;
		}
		UClass* C = Obj->GetClass();
		for (TFieldIterator<FProperty> It(C); It; ++It)
		{
			FProperty* Prop = *It;
			if (!Prop || Prop->HasAnyPropertyFlags(CPF_Transient))
			{
				continue;
			}
			const UClass* Owner = Prop->GetOwnerClass();
			if (Owner == USaveGame::StaticClass() || Owner == UObject::StaticClass())
			{
				continue;
			}
			const FString Authored = Prop->GetAuthoredName();
			if (FieldFilter && FieldFilter->Num() > 0 && !FieldFilter->Contains(Authored) && !FieldFilter->Contains(Prop->GetName()))
			{
				continue;
			}
			TSharedPtr<FJsonValue> V = FJsonObjectConverter::UPropertyToJsonValue(Prop, Prop->ContainerPtrToValuePtr<void>(Obj));
			if (V.IsValid())
			{
				OutValues->SetField(Authored, V);
			}
		}
		return true;
	}
#endif // WITH_EDITOR

	TSharedPtr<FJsonObject> MakeRuntimeSchema(TFunction<void(FMcpSchemaBuilder&)> Fn)
	{
		FMcpSchemaBuilder B;
		if (Fn)
		{
			Fn(B);
		}
		B.Required({TEXT("action")});
		return B.Build();
	}
}

namespace McpRuntimeAuditTools
{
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
			TSharedPtr<FJsonObject> Schema = MakeRuntimeSchema(MoveTemp(SchemaFn));
			FMcpJsonFnRegistry::RegisterJsonFnTool(TEXT("runtime"), Action, Description,
				Schema, Flags | EMcpCallFlags::RequiresEditor, MoveTemp(Fn));
		};

		// ── ui_click ──────────────────────────────────────────────────────────
		Register(TEXT("ui_click"),
			TEXT("Click a UMG button in the PIE (or editor) world, matched by widget name, label text, or tooltip (wildcards allowed). method=event broadcasts OnClicked; method=click presses the Slate button when constructed (falls back to event)."),
			EMcpCallFlags::Mutating | EMcpCallFlags::NonTransactional,
			[](FMcpSchemaBuilder& B)
			{
				B.String(TEXT("button"), TEXT("Widget name, label text, or tooltip wildcard (e.g. Play or *Settings*)."));
				B.String(TEXT("method"), TEXT("click (default; Slate press when available) or event (OnClicked broadcast)."));
				B.Required({TEXT("button")});
			},
			[](const TSharedPtr<FJsonObject>& Args) -> FMcpResult
			{
#if WITH_EDITOR
				UWorld* World = AuditWorld();
				if (!World)
				{
					return FMcpResult::Error(TEXT("NO_LEVEL"), TEXT("No editor or PIE world available"));
				}
				FString Key;
				Args->TryGetStringField(TEXT("button"), Key);
				if (Key.IsEmpty())
				{
					return FMcpResult::Error(TEXT("INVALID_ARGUMENT"), TEXT("button is required"));
				}
				FString Method = TEXT("click");
				Args->TryGetStringField(TEXT("method"), Method);
				Method = Method.ToLower();
				if (Method != TEXT("click") && Method != TEXT("event"))
				{
					return FMcpResult::Error(TEXT("INVALID_ARGUMENT"), TEXT("method must be click or event"));
				}

				struct FHit { UButton* Button; UUserWidget* Owner; FString Label; FString Tooltip; };
				TArray<FHit> Hits;
				TArray<FString> AllLabels;
				for (TObjectIterator<UUserWidget> It; It; ++It)
				{
					UUserWidget* UW = *It;
					if (!IsValid(UW) || UW->GetWorld() != World || UW->IsTemplate())
					{
						continue;
					}
					TArray<UButton*> Buttons;
					CollectButtons(UW, Buttons);
					for (UButton* B : Buttons)
					{
						if (!B)
						{
							continue;
						}
						const FString Label = ButtonLabel(B);
						const FString Name = B->GetName();
						const FString Tooltip = B->GetToolTipText().ToString();
						const FString Display = Label.IsEmpty() ? Name : Label;
						AllLabels.AddUnique(Display);
						auto MatchStr = [&Key](const FString& S)
						{
							return S.Equals(Key, ESearchCase::IgnoreCase) || FWildcardString::IsMatch(*Key, *S);
						};
						if (MatchStr(Name) || MatchStr(Label) || MatchStr(Tooltip))
						{
							Hits.Add({B, UW, Label, Tooltip});
						}
					}
				}
				if (Hits.Num() == 0)
				{
					auto Data = MakeShared<FJsonObject>();
					TArray<TSharedPtr<FJsonValue>> NamesJson;
					for (const FString& L : AllLabels) NamesJson.Add(MakeShared<FJsonValueString>(L));
					Data->SetArrayField(TEXT("availableButtons"), NamesJson);
					FMcpResult R = FMcpResult::Error(TEXT("BUTTON_NOT_FOUND"),
						FString::Printf(TEXT("No visible button matching '%s' in the current world"), *Key));
					R.Data = Data;
					return R;
				}
				if (Hits.Num() > 1)
				{
					FString Candidates;
					for (const FHit& H : Hits)
					{
						Candidates += (Candidates.IsEmpty() ? TEXT("") : TEXT(", ")) + H.Button->GetName();
					}
					return FMcpResult::Error(TEXT("AMBIGUOUS_BUTTON"),
						FString::Printf(TEXT("'%s' matches %d buttons: %s"), *Key, Hits.Num(), *Candidates));
				}
				FHit Hit = Hits[0];
				if (!Hit.Button->GetIsEnabled())
				{
					return FMcpResult::Error(TEXT("BUTTON_DISABLED"),
						FString::Printf(TEXT("Button '%s' is disabled"), *Hit.Button->GetName()));
				}

				bool bSlatePressed = false;
				bool bEventFired = false;
				if (Method == TEXT("click"))
				{
					TSharedPtr<SWidget> Cached = Hit.Button->GetCachedWidget();
					if (Cached.IsValid() && Cached->GetTypeAsString() == TEXT("SButton"))
					{
#if !UE_BUILD_SHIPPING
						TSharedPtr<SButton> SlateButton = StaticCastSharedPtr<SButton>(Cached);
						if (SlateButton.IsValid())
						{
							SlateButton->SimulateClick();
							bSlatePressed = true;
						}
#endif
					}
				}
				if (!bSlatePressed)
				{
					Hit.Button->OnClicked.Broadcast();
					bEventFired = true;
				}

				auto Data = MakeShared<FJsonObject>();
				Data->SetStringField(TEXT("widget"), Hit.Button->GetName());
				Data->SetStringField(TEXT("owner"), Hit.Owner->GetName());
				Data->SetStringField(TEXT("label"), Hit.Label);
				if (!Hit.Tooltip.IsEmpty())
				{
					Data->SetStringField(TEXT("tooltip"), Hit.Tooltip);
				}
				Data->SetStringField(TEXT("method"), Method);
				Data->SetBoolField(TEXT("slatePressed"), bSlatePressed);
				Data->SetBoolField(TEXT("eventFired"), bEventFired);
				return FMcpResult::Ok(Data, FString::Printf(TEXT("Clicked '%s' (%s)"), *Hit.Button->GetName(), bSlatePressed ? TEXT("slate") : TEXT("event")));
#else
				return FMcpResult::Error(TEXT("NOT_IMPLEMENTED"), TEXT("runtime tools require an editor build"));
#endif
			});

		// ── ui_key ────────────────────────────────────────────────────────────
		Register(TEXT("ui_key"),
			TEXT("Send a Slate key event (tap/press/release) to the focused widget or game viewport, optionally focusing a named widget first. Use pie_input for gameplay Enhanced Input actions."),
			EMcpCallFlags::Mutating | EMcpCallFlags::NonTransactional,
			[](FMcpSchemaBuilder& B)
			{
				B.String(TEXT("key"), TEXT("Key name, e.g. Enter, SpaceBar, E, Escape."));
				B.String(TEXT("event"), TEXT("tap (default), press, or release."));
				B.Number(TEXT("seconds"), TEXT("Hold time for tap in seconds (default 0.05, max 5)."));
				B.String(TEXT("focus"), TEXT("Optional widget name/class (wildcards allowed) to give user focus before the key."));
				B.Required({TEXT("key")});
			},
			[](const TSharedPtr<FJsonObject>& Args) -> FMcpResult
			{
#if WITH_EDITOR
				if (!FSlateApplication::IsInitialized())
				{
					return FMcpResult::Error(TEXT("NO_SLATE"), TEXT("Slate is not initialized"));
				}
				UWorld* World = AuditWorld();
				if (!World)
				{
					return FMcpResult::Error(TEXT("NO_LEVEL"), TEXT("No editor or PIE world available"));
				}
				FString KeyName;
				Args->TryGetStringField(TEXT("key"), KeyName);
				if (KeyName.IsEmpty())
				{
					return FMcpResult::Error(TEXT("INVALID_ARGUMENT"), TEXT("key is required"));
				}
				FString Event = TEXT("tap");
				Args->TryGetStringField(TEXT("event"), Event);
				Event = Event.ToLower();
				if (Event != TEXT("tap") && Event != TEXT("press") && Event != TEXT("release"))
				{
					return FMcpResult::Error(TEXT("INVALID_ARGUMENT"), TEXT("event must be tap, press or release"));
				}
				double HoldSeconds = 0.05;
				Args->TryGetNumberField(TEXT("seconds"), HoldSeconds);
				HoldSeconds = FMath::Clamp(HoldSeconds, 0.0, 5.0);

				const FKey Key(*KeyName);
				if (!Key.IsValid())
				{
					return FMcpResult::Error(TEXT("UNKNOWN_KEY"), FString::Printf(TEXT("No key named '%s'"), *KeyName));
				}

				uint32 UserIndex = 0;
				if (APlayerController* PC = World->GetFirstPlayerController())
				{
					if (ULocalPlayer* LP = PC->GetLocalPlayer())
					{
						if (TSharedPtr<FSlateUser> User = LP->GetSlateUser())
						{
							UserIndex = static_cast<uint32>(User->GetUserIndex());
						}
					}
				}

				FString FocusName;
				Args->TryGetStringField(TEXT("focus"), FocusName);
				bool bFocused = false;
				if (!FocusName.IsEmpty())
				{
					TSharedPtr<SWidget> TargetWidget;
					for (TObjectIterator<UUserWidget> It; It; ++It)
					{
						UUserWidget* UW = *It;
						if (!IsValid(UW) || UW->GetWorld() != World || UW->IsTemplate())
						{
							continue;
						}
						TArray<UWidget*> All;
						if (UW->WidgetTree) UW->WidgetTree->GetAllWidgets(All);
						for (UWidget* W : All)
						{
							if (!W || !W->GetCachedWidget().IsValid()) continue;
							const FString Name = W->GetName();
							const FString Cls = W->GetClass()->GetName();
							if (Name.Equals(FocusName, ESearchCase::IgnoreCase) || Cls.Equals(FocusName, ESearchCase::IgnoreCase) ||
								FWildcardString::IsMatch(*FocusName, *Name) || FWildcardString::IsMatch(*FocusName, *Cls))
							{
								TargetWidget = W->GetCachedWidget();
								break;
							}
						}
						if (TargetWidget.IsValid()) break;
					}
					if (!TargetWidget.IsValid())
					{
						return FMcpResult::Error(TEXT("WIDGET_NOT_FOUND"),
							FString::Printf(TEXT("No constructed widget matching '%s'"), *FocusName));
					}
					bFocused = FSlateApplication::Get().SetUserFocus(UserIndex, TargetWidget, EFocusCause::SetDirectly);
				}

				const uint32* KeyCode = nullptr;
				const uint32* CharCode = nullptr;
				FInputKeyManager::Get().GetCodesFromKey(Key, KeyCode, CharCode);
				const uint32 KC = KeyCode ? *KeyCode : 0;
				const uint32 CC = CharCode ? *CharCode : 0;
				const FModifierKeysState Mods;
				const TSharedPtr<SWidget> FocusBefore = FSlateApplication::Get().GetUserFocusedWidget(UserIndex);

				FKeyEvent Down(Key, Mods, UserIndex, false, CC, KC);
				FKeyEvent Up(Key, Mods, UserIndex, false, CC, KC);

				bool bHandled = false;
				if (Event != TEXT("release"))
				{
					bHandled = FSlateApplication::Get().ProcessKeyDownEvent(Down);
					if (CC >= 32 && CC != 127)
					{
						FCharacterEvent CharEvent(static_cast<TCHAR>(CC), Mods, UserIndex, false);
						FSlateApplication::Get().ProcessKeyCharEvent(CharEvent);
					}
				}
				if (Event == TEXT("tap"))
				{
					if (HoldSeconds > 0.0)
					{
						FPlatformProcess::Sleep(static_cast<float>(HoldSeconds));
					}
					bHandled |= FSlateApplication::Get().ProcessKeyUpEvent(Up);
				}
				else if (Event == TEXT("release"))
				{
					bHandled = FSlateApplication::Get().ProcessKeyUpEvent(Up);
				}

				const TSharedPtr<SWidget> FocusAfter = FSlateApplication::Get().GetUserFocusedWidget(UserIndex);
				auto Data = MakeShared<FJsonObject>();
				Data->SetStringField(TEXT("key"), KeyName);
				Data->SetStringField(TEXT("event"), Event);
				Data->SetBoolField(TEXT("handled"), bHandled);
				Data->SetNumberField(TEXT("userIndex"), static_cast<double>(UserIndex));
				if (!FocusName.IsEmpty())
				{
					Data->SetStringField(TEXT("focusRequested"), FocusName);
					Data->SetBoolField(TEXT("focused"), bFocused);
				}
				Data->SetStringField(TEXT("focusedBefore"), FocusBefore.IsValid() ? FocusBefore->GetTypeAsString() : FString());
				Data->SetStringField(TEXT("focusedAfter"), FocusAfter.IsValid() ? FocusAfter->GetTypeAsString() : FString());
				return FMcpResult::Ok(Data, FString::Printf(TEXT("Sent key '%s' (%s)"), *KeyName, *Event));
#else
				return FMcpResult::Error(TEXT("NOT_IMPLEMENTED"), TEXT("runtime tools require an editor build"));
#endif
			});

		// ── ui_input_audit ────────────────────────────────────────────────────
		Register(TEXT("ui_input_audit"),
			TEXT("Audit legacy input bindings (UInputSettings): action/axis mappings, duplicate key bindings across actions, and unbound actions from loaded assets (best-effort)."),
			EMcpCallFlags::None,
			[](FMcpSchemaBuilder& B)
			{
				B.Integer(TEXT("maxBindings"), TEXT("Max bindings to list (default 200, max 1000)."));
			},
			[](const TSharedPtr<FJsonObject>& Args) -> FMcpResult
			{
#if WITH_EDITOR
				UInputSettings* Settings = UInputSettings::GetInputSettings();
				if (!Settings)
				{
					return FMcpResult::Error(TEXT("NO_INPUT_SETTINGS"), TEXT("UInputSettings unavailable"));
				}
				int32 MaxBindings = 200;
				Args->TryGetNumberField(TEXT("maxBindings"), MaxBindings);
				MaxBindings = FMath::Clamp(MaxBindings, 1, 1000);

				const TArray<FInputActionKeyMapping>& Actions = Settings->GetActionMappings();
				const TArray<FInputAxisKeyMapping>& Axes = Settings->GetAxisMappings();

				TArray<TSharedPtr<FJsonValue>> BindingsJson;
				TMap<FString, TArray<FString>> KeyToActions;
				TSet<FString> ActionNames;
				int32 Listed = 0;
				for (const FInputActionKeyMapping& M : Actions)
				{
					const FString ActionName = M.ActionName.ToString();
					const FString KeyName = M.Key.GetFName().ToString();
					ActionNames.Add(ActionName);
					KeyToActions.FindOrAdd(KeyName).AddUnique(ActionName);
					if (Listed < MaxBindings)
					{
						auto O = MakeShared<FJsonObject>();
						O->SetStringField(TEXT("type"), TEXT("action"));
						O->SetStringField(TEXT("name"), ActionName);
						O->SetStringField(TEXT("key"), KeyName);
						O->SetBoolField(TEXT("shift"), M.bShift != 0);
						O->SetBoolField(TEXT("ctrl"), M.bCtrl != 0);
						O->SetBoolField(TEXT("alt"), M.bAlt != 0);
						BindingsJson.Add(MakeShared<FJsonValueObject>(O));
						++Listed;
					}
				}
				for (const FInputAxisKeyMapping& M : Axes)
				{
					const FString AxisName = M.AxisName.ToString();
					const FString KeyName = M.Key.GetFName().ToString();
					KeyToActions.FindOrAdd(KeyName).AddUnique(TEXT("axis:") + AxisName);
					if (Listed < MaxBindings)
					{
						auto O = MakeShared<FJsonObject>();
						O->SetStringField(TEXT("type"), TEXT("axis"));
						O->SetStringField(TEXT("name"), AxisName);
						O->SetStringField(TEXT("key"), KeyName);
						O->SetNumberField(TEXT("scale"), M.Scale);
						BindingsJson.Add(MakeShared<FJsonValueObject>(O));
						++Listed;
					}
				}

				TArray<TSharedPtr<FJsonValue>> Conflicts;
				for (const auto& Pair : KeyToActions)
				{
					if (Pair.Value.Num() > 1)
					{
						auto O = MakeShared<FJsonObject>();
						O->SetStringField(TEXT("key"), Pair.Key);
						TArray<TSharedPtr<FJsonValue>> Names;
						for (const FString& N : Pair.Value) Names.Add(MakeShared<FJsonValueString>(N));
						O->SetArrayField(TEXT("boundTo"), Names);
						Conflicts.Add(MakeShared<FJsonValueObject>(O));
					}
				}

				auto Data = MakeShared<FJsonObject>();
				Data->SetNumberField(TEXT("actionMappings"), Actions.Num());
				Data->SetNumberField(TEXT("axisMappings"), Axes.Num());
				Data->SetNumberField(TEXT("uniqueActions"), ActionNames.Num());
				Data->SetNumberField(TEXT("conflictKeys"), Conflicts.Num());
				Data->SetArrayField(TEXT("keyConflicts"), Conflicts);
				Data->SetArrayField(TEXT("bindings"), BindingsJson);
				Data->SetBoolField(TEXT("listedTruncated"), (Actions.Num() + Axes.Num()) > Listed);
				return FMcpResult::Ok(Data, FString::Printf(TEXT("%d action / %d axis mappings, %d key conflicts"),
					Actions.Num(), Axes.Num(), Conflicts.Num()));
#else
				return FMcpResult::Error(TEXT("NOT_IMPLEMENTED"), TEXT("runtime tools require an editor build"));
#endif
			});

		// ── widget_render ─────────────────────────────────────────────────────
		Register(TEXT("widget_render"),
			TEXT("Render a Widget Blueprint or UserWidget class to PNG at a given resolution and return it as an MCP image block (requires a real RHI; unavailable under -nullrhi)."),
			EMcpCallFlags::None,
			[](FMcpSchemaBuilder& B)
			{
				B.String(TEXT("path"), TEXT("Widget Blueprint asset path (/Game/UI/WBP_Menu) or UserWidget class (/Script/Module.Class)."));
				B.Integer(TEXT("width"), TEXT("Render width in px (default 1280, 16..4096)."));
				B.Integer(TEXT("height"), TEXT("Render height in px (default 720, 16..4096)."));
				B.Bool(TEXT("inline"), TEXT("Return the PNG as an MCP image block (default true)."));
				B.String(TEXT("file"), TEXT("Optional output PNG path."));
				B.Required({TEXT("path")});
			},
			[](const TSharedPtr<FJsonObject>& Args) -> FMcpResult
			{
#if WITH_EDITOR
				if (!FApp::CanEverRender())
				{
					return FMcpResult::Error(TEXT("RHI_UNAVAILABLE"),
						TEXT("widget rendering needs a real RHI; this editor runs with -nullrhi (use a GUI/offscreen run)."));
				}
				FString Path;
				Args->TryGetStringField(TEXT("path"), Path);
				int32 Width = 1280, Height = 720;
				Args->TryGetNumberField(TEXT("width"), Width);
				Args->TryGetNumberField(TEXT("height"), Height);
				Width = FMath::Clamp(Width, 16, 4096);
				Height = FMath::Clamp(Height, 16, 4096);
				bool bInline = true;
				Args->TryGetBoolField(TEXT("inline"), bInline);

				FString Kind, Error;
				UClass* Cls = ResolveUserWidgetClass(Path, Kind, Error);
				if (!Cls)
				{
					return FMcpResult::Error(TEXT("ASSET_NOT_FOUND"), Error);
				}
				UWorld* World = AuditWorld();
				if (!World)
				{
					return FMcpResult::Error(TEXT("NO_LEVEL"), TEXT("No editor or PIE world available"));
				}
				UUserWidget* Inst = CreateWidget<UUserWidget>(World, TSubclassOf<UUserWidget>(Cls));
				if (!Inst)
				{
					return FMcpResult::Error(TEXT("CREATE_FAILED"), TEXT("Could not create widget instance"));
				}
				TSharedRef<SWidget> Slate = Inst->TakeWidget();
				FWidgetRenderer* Renderer = new FWidgetRenderer(/*bUseGammaCorrection*/ true);
				const FVector2D DrawSize(static_cast<double>(Width), static_cast<double>(Height));
				UTextureRenderTarget2D* RT = FWidgetRenderer::CreateTargetFor(DrawSize, TF_Bilinear, true);
				if (!RT)
				{
					BeginCleanup(Renderer);
					Inst->MarkAsGarbage();
					return FMcpResult::Error(TEXT("RHI_UNAVAILABLE"), TEXT("Could not create a widget render target"));
				}
				Renderer->DrawWidget(RT, Slate, DrawSize, 0.f);
				Renderer->DrawWidget(RT, Slate, DrawSize, 0.016f); // layout settled on second pass
				FlushRenderingCommands();
				FImage Image;
				const bool bRead = FImageUtils::GetRenderTargetImage(RT, Image);
				BeginCleanup(Renderer);
				Inst->MarkAsGarbage();
				if (!bRead || Image.SizeX <= 0 || Image.SizeY <= 0)
				{
					return FMcpResult::Error(TEXT("CAPTURE_FAILED"), TEXT("Could not read the rendered widget pixels"));
				}
				Image.ChangeFormat(ERawImageFormat::BGRA8, EGammaSpace::sRGB);
				const TArrayView64<FColor> View = Image.AsBGRA8();
				TArray<FColor> Pixels;
				Pixels.Append(View.GetData(), static_cast<int32>(View.Num()));
				int64 NonBlack = 0;
				for (const FColor& C : Pixels)
				{
					if (C.R > 8 || C.G > 8 || C.B > 8) ++NonBlack;
				}
				TArray<uint8> Png;
				if (!EncodePngLocal(Pixels, Image.SizeX, Image.SizeY, Png))
				{
					return FMcpResult::Error(TEXT("ENCODE_FAILED"), TEXT("PNG encoding failed"));
				}
				FString File;
				Args->TryGetStringField(TEXT("file"), File);
				if (File.IsEmpty())
				{
					const FString Dir = FPaths::ProjectSavedDir() / TEXT("McpScreenshots");
					IFileManager::Get().MakeDirectory(*Dir, true);
					File = Dir / FString::Printf(TEXT("widget_%s_%s.png"), *Cls->GetName(), *NowStamp());
				}
				File = FPaths::ConvertRelativePathToFull(File);
				if (!FFileHelper::SaveArrayToFile(Png, *File))
				{
					return FMcpResult::Error(TEXT("SAVE_FAILED"), FString::Printf(TEXT("Could not write %s"), *File));
				}

				auto Data = MakeShared<FJsonObject>();
				Data->SetStringField(TEXT("file"), File);
				Data->SetStringField(TEXT("class"), Cls->GetPathName());
				Data->SetStringField(TEXT("source"), Kind);
				Data->SetNumberField(TEXT("width"), Image.SizeX);
				Data->SetNumberField(TEXT("height"), Image.SizeY);
				Data->SetNumberField(TEXT("bytes"), Png.Num());
				Data->SetNumberField(TEXT("nonBlackPercent"),
					FMath::RoundToDouble(10000.0 * static_cast<double>(NonBlack) / FMath::Max<int64>(1, Pixels.Num())) / 100.0);
				FMcpResult R = FMcpResult::Ok(Data, FString::Printf(TEXT("Rendered %dx%d widget PNG (%d bytes)"), Image.SizeX, Image.SizeY, Png.Num()));
				if (NonBlack == 0)
				{
					R.Warnings.Add(TEXT("Rendered image is empty (nothing visible was drawn)."));
				}
				if (bInline)
				{
					FMcpImageBlock Block;
					Block.MimeType = TEXT("image/png");
					Block.DataBase64 = FBase64::Encode(Png.GetData(), Png.Num());
					R.Images.Add(MoveTemp(Block));
				}
				return R;
#else
				return FMcpResult::Error(TEXT("NOT_IMPLEMENTED"), TEXT("runtime tools require an editor build"));
#endif
			});

		// ── text_overflow_audit ───────────────────────────────────────────────
		Register(TEXT("text_overflow_audit"),
			TEXT("Measure every visible TextBlock of a Widget Blueprint against its allotted slot width and list text that overflows (unwrapped or wider than the slot; ScaleBox text is reported as scaled)."),
			EMcpCallFlags::None,
			[](FMcpSchemaBuilder& B)
			{
				B.String(TEXT("path"), TEXT("Widget Blueprint asset path or UserWidget class."));
				B.Number(TEXT("tolerance"), TEXT("Slack in pixels before text counts as too wide (default 1)."));
				B.Bool(TEXT("includeFits"), TEXT("List every measured TextBlock, not only the overflows (default false)."));
				B.Required({TEXT("path")});
			},
			[](const TSharedPtr<FJsonObject>& Args) -> FMcpResult
			{
#if WITH_EDITOR
				FString Path;
				Args->TryGetStringField(TEXT("path"), Path);
				double Tol = 1.0;
				Args->TryGetNumberField(TEXT("tolerance"), Tol);
				Tol = FMath::Max(0.0, Tol);
				bool bAll = false;
				Args->TryGetBoolField(TEXT("includeFits"), bAll);

				FString Kind, Error;
				UClass* Cls = ResolveUserWidgetClass(Path, Kind, Error);
				if (!Cls)
				{
					return FMcpResult::Error(TEXT("ASSET_NOT_FOUND"), Error);
				}
				UWorld* World = AuditWorld();
				if (!World)
				{
					return FMcpResult::Error(TEXT("NO_LEVEL"), TEXT("No editor or PIE world available"));
				}
				UUserWidget* Inst = CreateWidget<UUserWidget>(World, TSubclassOf<UUserWidget>(Cls));
				if (!Inst)
				{
					return FMcpResult::Error(TEXT("CREATE_FAILED"), TEXT("Could not create widget instance"));
				}
				TSharedRef<SWidget> Slate = Inst->TakeWidget();
				Slate->SlatePrepass(1.0f);
				// Painting one frame through FWidgetRenderer lays the tree out so
				// GetCachedGeometry() reports the real slot width. Without a real
				// RHI (-nullrhi) layout never runs and only overflows that can be
				// inferred from desired width are reported.
				FWidgetRenderer* LayoutRenderer = nullptr;
				UTextureRenderTarget2D* LayoutRT = nullptr;
				if (FApp::CanEverRender())
				{
					LayoutRenderer = new FWidgetRenderer(/*bUseGammaCorrection*/ true);
					LayoutRT = FWidgetRenderer::CreateTargetFor(FVector2D(1920, 1080), TF_Bilinear, true);
					if (LayoutRT)
					{
						LayoutRenderer->DrawWidget(LayoutRT, Slate, FVector2D(1920, 1080), 0.f);
						LayoutRenderer->DrawWidget(LayoutRT, Slate, FVector2D(1920, 1080), 0.016f);
						FlushRenderingCommands();
					}
				}

				FSlateRenderer* Renderer = FSlateApplication::IsInitialized() ? FSlateApplication::Get().GetRenderer() : nullptr;
				if (!Renderer)
				{
					if (LayoutRenderer) BeginCleanup(LayoutRenderer);
					Inst->MarkAsGarbage();
					return FMcpResult::Error(TEXT("NO_SLATE_RENDERER"), TEXT("Slate renderer is unavailable; text measurement requires Slate"));
				}
				const TSharedRef<FSlateFontMeasure> FontMeasure = Renderer->GetFontMeasureService();

				TArray<UWidget*> All;
				if (Inst->WidgetTree)
				{
					Inst->WidgetTree->GetAllWidgets(All);
				}
				int32 Total = 0, Hidden = 0, NotLaidOut = 0, Fits = 0, Over = 0, Scaled = 0;
				TArray<TSharedPtr<FJsonValue>> Overflows, Rows;
				for (UWidget* W : All)
				{
					UTextBlock* TB = Cast<UTextBlock>(W);
					if (!TB)
					{
						continue;
					}
					++Total;
					if (!TB->IsVisible())
					{
						++Hidden;
						continue;
					}
					const FString Text = TB->GetText().ToString();
					if (Text.IsEmpty())
					{
						continue;
					}
					TSharedPtr<SWidget> SW = TB->GetCachedWidget();
					const double Allotted = SW.IsValid() ? static_cast<double>(TB->GetCachedGeometry().GetLocalSize().X) : 0.0;
					if (!SW.IsValid() || Allotted < 1.0)
					{
						++NotLaidOut;
						continue;
					}
					const bool bAutoWrap = TB->GetAutoWrapText();
					const double WrapAt = static_cast<double>(TB->GetWrapTextAt());
					const bool bWrap = bAutoWrap || WrapAt > 0.0;
					const double Desired = static_cast<double>(FontMeasure->Measure(FStringView(Text), TB->GetFont()).X);
					bool bScaled = false;
					for (UWidget* Parent = TB->GetParent(); Parent; Parent = Parent->GetParent())
					{
						if (Parent->GetClass()->GetName().Contains(TEXT("ScaleBox")))
						{
							bScaled = true;
							break;
						}
					}
					FString Verdict, Reason;
					bool bIsOverflow = false;
					if (Desired <= Allotted + Tol)
					{
						Verdict = TEXT("fits");
						++Fits;
					}
					else if (bScaled)
					{
						Verdict = TEXT("scaled");
						Reason = TEXT("inside a ScaleBox: text is scaled to fit rather than clipped");
						++Scaled;
					}
					else if (bWrap)
					{
						const double WrapWidth = bAutoWrap ? (WrapAt > 0.0 ? FMath::Min(WrapAt, Allotted) : Allotted) : WrapAt;
						if (WrapWidth > Allotted + Tol)
						{
							bIsOverflow = true;
							Verdict = TEXT("overflow");
							Reason = FString::Printf(TEXT("WrapTextAt %.0f px is wider than the slot (%.0f px)"), WrapWidth, Allotted);
						}
						else
						{
							Verdict = TEXT("wraps");
						}
					}
					else
					{
						bIsOverflow = true;
						Verdict = TEXT("overflow");
						Reason = FString::Printf(TEXT("text wants %.0f px, slot gives %.0f px and the TextBlock does not wrap"), Desired, Allotted);
					}
					if (bIsOverflow) ++Over;

					auto RowObj = MakeShared<FJsonObject>();
					RowObj->SetStringField(TEXT("widget"), TB->GetName());
					RowObj->SetStringField(TEXT("text"), Text.Left(80));
					RowObj->SetNumberField(TEXT("desiredWidth"), FMath::RoundToDouble(Desired * 10.0) / 10.0);
					RowObj->SetNumberField(TEXT("allottedWidth"), FMath::RoundToDouble(Allotted * 10.0) / 10.0);
					RowObj->SetBoolField(TEXT("wrap"), bWrap);
					RowObj->SetBoolField(TEXT("scaled"), bScaled);
					RowObj->SetStringField(TEXT("verdict"), Verdict);
					if (!Reason.IsEmpty()) RowObj->SetStringField(TEXT("reason"), Reason);
					if (bIsOverflow) Overflows.Add(MakeShared<FJsonValueObject>(RowObj));
					if (bAll) Rows.Add(MakeShared<FJsonValueObject>(RowObj));
				}
				if (LayoutRenderer) BeginCleanup(LayoutRenderer);
				Inst->MarkAsGarbage();

				auto Data = MakeShared<FJsonObject>();
				Data->SetStringField(TEXT("widget"), Cls->GetPathName());
				Data->SetStringField(TEXT("source"), Kind);
				Data->SetNumberField(TEXT("textBlocks"), Total);
				Data->SetNumberField(TEXT("fit"), Fits);
				Data->SetNumberField(TEXT("overflowCount"), Over);
				Data->SetNumberField(TEXT("scaled"), Scaled);
				Data->SetNumberField(TEXT("hidden"), Hidden);
				Data->SetNumberField(TEXT("notLaidOut"), NotLaidOut);
				Data->SetNumberField(TEXT("tolerance"), Tol);
				Data->SetArrayField(TEXT("overflows"), Overflows);
				if (bAll) Data->SetArrayField(TEXT("all"), Rows);
				Data->SetStringField(TEXT("verdict"), Over > 0 ? TEXT("overflow") : TEXT("clean"));
				return FMcpResult::Ok(Data, FString::Printf(TEXT("%d overflow(s) of %d text blocks (%d measured, %d not laid out)"),
					Over, Total, Fits + Over + Scaled, NotLaidOut));
#else
				return FMcpResult::Error(TEXT("NOT_IMPLEMENTED"), TEXT("runtime tools require an editor build"));
#endif
			});

		// ── savegame_get ──────────────────────────────────────────────────────
		Register(TEXT("savegame_get"),
			TEXT("Read a SaveGame slot from Saved/SaveGames (or list slots when slot is omitted): class, UPROPERTY values, file size, and whether extra trailer bytes exist."),
			EMcpCallFlags::None,
			[](FMcpSchemaBuilder& B)
			{
				B.String(TEXT("slot"), TEXT("Slot name; omit to list slots."));
				B.Integer(TEXT("userIndex"), TEXT("Platform user index (default 0)."));
				B.Array(TEXT("fields"), TEXT("Only these UPROPERTY names (default: all)."));
			},
			[](const TSharedPtr<FJsonObject>& Args) -> FMcpResult
			{
#if WITH_EDITOR
				FString Slot;
				Args->TryGetStringField(TEXT("slot"), Slot);
				int32 UserIndex = 0;
				Args->TryGetNumberField(TEXT("userIndex"), UserIndex);
				if (Slot.IsEmpty())
				{
					TArray<FString> Files;
					const FString Dir = FPaths::ProjectSavedDir() / TEXT("SaveGames");
					IFileManager::Get().FindFiles(Files, *(Dir / TEXT("*.sav")), true, false);
					TArray<TSharedPtr<FJsonValue>> SlotsJson;
					for (const FString& F : Files)
					{
						auto O = MakeShared<FJsonObject>();
						O->SetStringField(TEXT("slot"), FPaths::GetBaseFilename(F));
						O->SetNumberField(TEXT("bytes"), static_cast<double>(IFileManager::Get().FileSize(*(Dir / F))));
						SlotsJson.Add(MakeShared<FJsonValueObject>(O));
					}
					auto Data = MakeShared<FJsonObject>();
					Data->SetStringField(TEXT("folder"), FPaths::ConvertRelativePathToFull(Dir));
					Data->SetArrayField(TEXT("slots"), SlotsJson);
					return FMcpResult::Ok(Data, FString::Printf(TEXT("%d save slot(s)"), SlotsJson.Num()));
				}
				USaveGame* Obj = UGameplayStatics::LoadGameFromSlot(Slot, UserIndex);
				if (!Obj)
				{
					return FMcpResult::Error(TEXT("SLOT_NOT_FOUND"), FString::Printf(TEXT("No loadable save slot '%s' for user %d"), *Slot, UserIndex));
				}
				TArray<FString> Filter;
				const TArray<TSharedPtr<FJsonValue>>* FieldsArr = nullptr;
				if (Args->TryGetArrayField(TEXT("fields"), FieldsArr) && FieldsArr)
				{
					for (const TSharedPtr<FJsonValue>& V : *FieldsArr)
					{
						FString S;
						if (V.IsValid() && V->TryGetString(S)) Filter.Add(S);
					}
				}
				TSharedPtr<FJsonObject> Values;
				FString SerErr;
				SerializeSaveGame(Obj, Filter.Num() > 0 ? &Filter : nullptr, Values, SerErr);
				const FString File = FPaths::ProjectSavedDir() / TEXT("SaveGames") / (Slot + TEXT(".sav"));
				const int64 FileSize = IFileManager::Get().FileSize(*File);
				TArray<uint8> MemBytes;
				UGameplayStatics::SaveGameToMemory(Obj, MemBytes);
				const int64 Trailer = FileSize > 0 ? FMath::Max<int64>(0, FileSize - MemBytes.Num()) : 0;

				auto Data = MakeShared<FJsonObject>();
				Data->SetStringField(TEXT("slot"), Slot);
				Data->SetStringField(TEXT("class"), Obj->GetClass()->GetPathName());
				Data->SetNumberField(TEXT("bytes"), static_cast<double>(FileSize));
				Data->SetNumberField(TEXT("memoryBytes"), MemBytes.Num());
				Data->SetNumberField(TEXT("trailerBytes"), static_cast<double>(Trailer));
				Data->SetBoolField(TEXT("customFormat"), Trailer > 0);
				Data->SetObjectField(TEXT("values"), Values);
				FMcpResult R = FMcpResult::Ok(Data, FString::Printf(TEXT("Loaded save slot '%s' (%s)"), *Slot, *Obj->GetClass()->GetName()));
				if (Trailer > 0)
				{
					R.Warnings.Add(FString::Printf(TEXT("File has %lld bytes beyond the engine serialization; savegame_set will not rewrite it safely."), Trailer));
				}
				return R;
#else
				return FMcpResult::Error(TEXT("NOT_IMPLEMENTED"), TEXT("runtime tools require an editor build"));
#endif
			});

		// ── savegame_set ──────────────────────────────────────────────────────
		Register(TEXT("savegame_set"),
			TEXT("Write UPROPERTY values into a SaveGame slot, save it and read the slot back to verify. Creates a missing slot when class is supplied. Refused while PIE is active."),
			EMcpCallFlags::Mutating | EMcpCallFlags::NonTransactional,
			[](FMcpSchemaBuilder& B)
			{
				B.String(TEXT("slot"), TEXT("Slot name (required)."));
				B.Object(TEXT("values"), TEXT("Field name -> JSON value object (required)."));
				B.Integer(TEXT("userIndex"), TEXT("Platform user index (default 0)."));
				B.String(TEXT("class"), TEXT("USaveGame subclass path/name used to create a missing slot (e.g. /Script/MyModule.MySaveGame)."));
				B.Required({TEXT("slot"), TEXT("values")});
			},
			[](const TSharedPtr<FJsonObject>& Args) -> FMcpResult
			{
#if WITH_EDITOR
				if (GEditor && GEditor->IsPlaySessionInProgress())
				{
					return FMcpResult::Error(TEXT("PIE_ACTIVE"), TEXT("savegame_set is refused while PIE is running; the game can overwrite the slot"));
				}
				FString Slot;
				Args->TryGetStringField(TEXT("slot"), Slot);
				if (Slot.IsEmpty())
				{
					return FMcpResult::Error(TEXT("INVALID_ARGUMENT"), TEXT("slot is required"));
				}
				const TSharedPtr<FJsonObject>* ValuesPtr = nullptr;
				if (!Args->TryGetObjectField(TEXT("values"), ValuesPtr) || !ValuesPtr || !ValuesPtr->IsValid())
				{
					return FMcpResult::Error(TEXT("INVALID_ARGUMENT"), TEXT("values object is required"));
				}
				int32 UserIndex = 0;
				Args->TryGetNumberField(TEXT("userIndex"), UserIndex);

				const bool bExists = UGameplayStatics::DoesSaveGameExist(Slot, UserIndex);
				USaveGame* Obj = nullptr;
				if (bExists)
				{
					Obj = UGameplayStatics::LoadGameFromSlot(Slot, UserIndex);
					if (!Obj)
					{
						return FMcpResult::Error(TEXT("LOAD_FAILED"), FString::Printf(TEXT("Slot '%s' exists but could not be loaded as a SaveGame"), *Slot));
					}
				}
				else
				{
					FString ClassName;
					Args->TryGetStringField(TEXT("class"), ClassName);
					UClass* SaveCls = nullptr;
					if (!ParseSaveGameClass(ClassName, SaveCls))
					{
						return FMcpResult::Error(TEXT("SLOT_NOT_FOUND"),
							FString::Printf(TEXT("Slot '%s' does not exist and no valid SaveGame 'class' was supplied"), *Slot));
					}
					Obj = UGameplayStatics::CreateSaveGameObject(TSubclassOf<USaveGame>(SaveCls));
					if (!Obj)
					{
						return FMcpResult::Error(TEXT("CREATE_FAILED"), TEXT("Could not create SaveGame object"));
					}
				}

				// Validate every field before mutating the object: nothing is
				// changed when any value is unknown or cannot be converted.
				TArray<TPair<FProperty*, TSharedPtr<FJsonValue>>> Plan;
				TArray<FString> Failed;
				for (const auto& KV : (*ValuesPtr)->Values)
				{
					const FString FieldName(*KV.Key);
					FProperty* Prop = nullptr;
					for (TFieldIterator<FProperty> It(Obj->GetClass()); It; ++It)
					{
						if (It->GetAuthoredName().Equals(FieldName, ESearchCase::IgnoreCase) ||
							It->GetName().Equals(FieldName, ESearchCase::IgnoreCase))
						{
							Prop = *It;
							break;
						}
					}
					if (!Prop)
					{
						Failed.Add(FString::Printf(TEXT("%s: no such UPROPERTY"), *FieldName));
						continue;
					}
					Plan.Emplace(Prop, KV.Value);
				}
				if (Failed.Num() > 0)
				{
					auto Data = MakeShared<FJsonObject>();
					TArray<TSharedPtr<FJsonValue>> FJ;
					for (const FString& F : Failed) FJ.Add(MakeShared<FJsonValueString>(F));
					Data->SetArrayField(TEXT("failed"), FJ);
					FMcpResult R = FMcpResult::Error(TEXT("INVALID_VALUES"), FString::Printf(TEXT("Nothing saved: %s"), *FString::Join(Failed, TEXT("; "))));
					R.Data = Data;
					return R;
				}
				// Convert every value into a scratch instance first, so a bad
				// value leaves the real object (and slot) untouched.
				USaveGame* Scratch = UGameplayStatics::CreateSaveGameObject(TSubclassOf<USaveGame>(Obj->GetClass()));
				if (!Scratch)
				{
					return FMcpResult::Error(TEXT("CREATE_FAILED"), TEXT("Could not create scratch SaveGame object"));
				}
				for (const TPair<FProperty*, TSharedPtr<FJsonValue>>& Step : Plan)
				{
					FProperty* Prop = Step.Key;
					if (!Prop) continue;
					void* Dest = Prop->ContainerPtrToValuePtr<void>(Scratch);
					if (!FJsonObjectConverter::JsonValueToUProperty(Step.Value, Prop, Dest))
					{
						Failed.Add(FString::Printf(TEXT("%s: value could not be converted to %s"), *Prop->GetName(), *Prop->GetClass()->GetName()));
					}
				}
				if (Failed.Num() > 0)
				{
					auto Data = MakeShared<FJsonObject>();
					TArray<TSharedPtr<FJsonValue>> FJ;
					for (const FString& F : Failed) FJ.Add(MakeShared<FJsonValueString>(F));
					Data->SetArrayField(TEXT("failed"), FJ);
					FMcpResult R = FMcpResult::Error(TEXT("INVALID_VALUES"), FString::Printf(TEXT("Nothing saved: %s"), *FString::Join(Failed, TEXT("; "))));
					R.Data = Data;
					return R;
				}
				TArray<FString> Applied;
				for (const TPair<FProperty*, TSharedPtr<FJsonValue>>& Step : Plan)
				{
					FProperty* Prop = Step.Key;
					if (!Prop) continue;
					FJsonObjectConverter::JsonValueToUProperty(Step.Value, Prop, Prop->ContainerPtrToValuePtr<void>(Obj));
					Applied.Add(Prop->GetAuthoredName());
				}
				if (!UGameplayStatics::SaveGameToSlot(Obj, Slot, UserIndex))
				{
					return FMcpResult::Error(TEXT("SAVE_FAILED"), FString::Printf(TEXT("SaveGameToSlot failed for '%s'"), *Slot));
				}

				// Read back from disk and verify every applied field.
				USaveGame* Reloaded = UGameplayStatics::LoadGameFromSlot(Slot, UserIndex);
				if (!Reloaded)
				{
					return FMcpResult::Error(TEXT("READBACK_FAILED"), FString::Printf(TEXT("Slot '%s' could not be reloaded after save"), *Slot));
				}
				TSharedPtr<FJsonObject> Before, After;
				FString E;
				SerializeSaveGame(Obj, nullptr, Before, E);
				SerializeSaveGame(Reloaded, nullptr, After, E);
				TArray<TSharedPtr<FJsonValue>> Mismatches;
				for (const FString& Field : Applied)
				{
					TSharedPtr<FJsonValue> V0 = Before.IsValid() ? Before->TryGetField(Field) : nullptr;
					TSharedPtr<FJsonValue> V1 = After.IsValid() ? After->TryGetField(Field) : nullptr;
					// Compare canonical JSON text so string and non-string types compare the same way.
					auto Canon = [](const TSharedPtr<FJsonValue>& V) -> FString
					{
						if (!V.IsValid()) return FString();
						if (V->Type == EJson::String) return V->AsString();
						FString S;
						TSharedRef<TJsonWriter<TCHAR, TCondensedJsonPrintPolicy<TCHAR>>> W =
							TJsonWriterFactory<TCHAR, TCondensedJsonPrintPolicy<TCHAR>>::Create(&S);
						FJsonSerializer::Serialize(V, FString(), W);
						return S;
					};
					if (Canon(V0) != Canon(V1))
					{
						Mismatches.Add(MakeShared<FJsonValueString>(FString::Printf(TEXT("%s: wrote %s read %s"), *Field, *Canon(V0), *Canon(V1))));
					}
				}

				auto Data = MakeShared<FJsonObject>();
				Data->SetStringField(TEXT("slot"), Slot);
				Data->SetStringField(TEXT("class"), Reloaded->GetClass()->GetPathName());
				Data->SetBoolField(TEXT("created"), !bExists);
				TArray<TSharedPtr<FJsonValue>> AppliedJson;
				for (const FString& F : Applied) AppliedJson.Add(MakeShared<FJsonValueString>(F));
				Data->SetArrayField(TEXT("applied"), AppliedJson);
				Data->SetObjectField(TEXT("values"), After);
				if (Mismatches.Num() > 0)
				{
					Data->SetArrayField(TEXT("mismatches"), Mismatches);
					FMcpResult R = FMcpResult::Error(TEXT("READBACK_MISMATCH"),
						FString::Printf(TEXT("%d field(s) did not survive save/load"), Mismatches.Num()));
					R.Data = Data;
					return R;
				}
				return FMcpResult::Ok(Data, FString::Printf(TEXT("Saved and verified %d field(s) in slot '%s'"), Applied.Num(), *Slot));
#else
				return FMcpResult::Error(TEXT("NOT_IMPLEMENTED"), TEXT("runtime tools require an editor build"));
#endif
			});

		// ── level_audit ───────────────────────────────────────────────────────
		Register(TEXT("level_audit"),
			TEXT("Read-only audit of the current world: hidden actors, idle static-mesh actors, and placeholder/kit meshes."),
			EMcpCallFlags::None,
			[](FMcpSchemaBuilder& B)
			{
				B.Integer(TEXT("maxList"), TEXT("Max actors listed per group (default 100, max 500)."));
				B.Array(TEXT("meshPatterns"), TEXT("Wildcards matched against the mesh path/name (default /Engine/BasicShapes/* and *placeholder*/*kit*)."));
			},
			[](const TSharedPtr<FJsonObject>& Args) -> FMcpResult
			{
#if WITH_EDITOR
				UWorld* World = AuditWorld();
				if (!World)
				{
					return FMcpResult::Error(TEXT("NO_LEVEL"), TEXT("No editor or PIE world available"));
				}
				int32 MaxList = 100;
				Args->TryGetNumberField(TEXT("maxList"), MaxList);
				MaxList = FMath::Clamp(MaxList, 1, 500);
				TArray<FString> Patterns;
				const TArray<TSharedPtr<FJsonValue>>* PatArr = nullptr;
				if (Args->TryGetArrayField(TEXT("meshPatterns"), PatArr) && PatArr)
				{
					for (const TSharedPtr<FJsonValue>& V : *PatArr)
					{
						FString S;
						if (V.IsValid() && V->TryGetString(S) && !S.IsEmpty()) Patterns.Add(S);
					}
				}
				else
				{
					Patterns = { TEXT("/Engine/BasicShapes/*"), TEXT("*placeholder*"), TEXT("*kit*") };
				}
				auto MeshMatches = [&Patterns](const FString& MeshPath, const FString& MeshName)
				{
					for (const FString& P : Patterns)
					{
						if (FWildcardString::IsMatch(*P, *MeshPath) || FWildcardString::IsMatch(*P, *MeshName))
						{
							return true;
						}
					}
					return false;
				};

				TArray<TSharedPtr<FJsonValue>> HiddenJson, IdleJson, PlaceholderJson;
				TArray<FString> Hidden, Idle, Placeholder;
				int32 Scanned = 0, MeshActors = 0, UnloadedStreaming = 0;
				for (int32 i = 0; i < World->GetStreamingLevels().Num(); ++i)
				{
					if (World->GetStreamingLevels()[i] && !World->GetStreamingLevels()[i]->GetLoadedLevel()) ++UnloadedStreaming;
				}
				for (TActorIterator<AActor> It(World); It; ++It)
				{
					AActor* A = *It;
					if (!IsValid(A) || A->IsTemplate()) continue;
					++Scanned;
					const FString Label = A->GetActorLabel();
					const FString Path = A->GetPathName();
					const FString ClassName = A->GetClass()->GetName();
					auto AddFinding = [&](const FString& Reason)
					{
						auto O = MakeShared<FJsonObject>();
						O->SetStringField(TEXT("label"), Label);
						O->SetStringField(TEXT("path"), Path);
						O->SetStringField(TEXT("class"), ClassName);
						O->SetStringField(TEXT("reason"), Reason);
						return O;
					};

					UStaticMeshComponent* SMC = A->FindComponentByClass<UStaticMeshComponent>();
					if (SMC)
					{
						++MeshActors;
						const UStaticMesh* Mesh = SMC->GetStaticMesh();
						const FString MeshPath = Mesh ? Mesh->GetPathName() : FString();
						const FString MeshName = Mesh ? Mesh->GetName() : FString();
						if (!MeshPath.IsEmpty() && MeshMatches(MeshPath, MeshName))
						{
							if (Placeholder.Num() < MaxList)
							{
								Placeholder.Add(Label);
								auto O = AddFinding(FString::Printf(TEXT("placeholder mesh: %s"), *MeshPath));
								O->SetStringField(TEXT("mesh"), MeshPath);
								PlaceholderJson.Add(MakeShared<FJsonValueObject>(O));
							}
						}
					}
					if (A->IsHidden() || (SMC && (SMC->bHiddenInGame || !SMC->IsVisible())))
					{
						if (Hidden.Num() < MaxList)
						{
							Hidden.Add(Label);
							HiddenJson.Add(MakeShared<FJsonValueObject>(AddFinding(A->IsHidden() ? TEXT("actor hidden") : TEXT("mesh hidden/invisible"))));
						}
					}
					if (A->IsA<AStaticMeshActor>() && !A->IsActorTickEnabled())
					{
						TArray<UActorComponent*> Comps;
						A->GetComponents(Comps);
						bool bHasGameplayComp = false;
						bool bAnyTicking = false;
						for (UActorComponent* C : Comps)
						{
							if (!C) continue;
							if (C->IsComponentTickEnabled()) bAnyTicking = true;
							const FString CName = C->GetClass()->GetName();
							if (C->IsA<UStaticMeshComponent>() || C->GetClass() == USceneComponent::StaticClass() ||
								CName.Contains(TEXT("Billboard")) || CName.Contains(TEXT("Arrow")))
							{
								continue;
							}
							bHasGameplayComp = true;
						}
						if (!bHasGameplayComp && !bAnyTicking)
						{
							if (Idle.Num() < MaxList)
							{
								Idle.Add(Label);
								IdleJson.Add(MakeShared<FJsonValueObject>(AddFinding(TEXT("static mesh actor with only passive components and no ticking"))));
							}
						}
					}
				}

				auto Data = MakeShared<FJsonObject>();
				Data->SetStringField(TEXT("world"), World->GetName());
				Data->SetBoolField(TEXT("isPIE"), World->IsPlayInEditor());
				Data->SetNumberField(TEXT("actorsScanned"), Scanned);
				Data->SetNumberField(TEXT("staticMeshActors"), MeshActors);
				Data->SetNumberField(TEXT("unloadedStreamingLevels"), UnloadedStreaming);
				Data->SetNumberField(TEXT("hiddenCount"), Hidden.Num());
				Data->SetNumberField(TEXT("idleCount"), Idle.Num());
				Data->SetNumberField(TEXT("placeholderCount"), Placeholder.Num());
				Data->SetArrayField(TEXT("hidden"), HiddenJson);
				Data->SetArrayField(TEXT("idle"), IdleJson);
				Data->SetArrayField(TEXT("placeholder"), PlaceholderJson);
				return FMcpResult::Ok(Data, FString::Printf(TEXT("Level audit: %d actors, %d hidden, %d idle, %d placeholder"),
					Scanned, Hidden.Num(), Idle.Num(), Placeholder.Num()));
#else
				return FMcpResult::Error(TEXT("NOT_IMPLEMENTED"), TEXT("runtime tools require an editor build"));
#endif
			});

		// ── image_compare ─────────────────────────────────────────────────────
		Register(TEXT("image_compare"),
			TEXT("Compare two PNG files pixel-by-pixel: mean/max channel difference, percentage over tolerance, and an optional diff PNG. Images of different sizes are resized to the first."),
			EMcpCallFlags::None,
			[](FMcpSchemaBuilder& B)
			{
				B.String(TEXT("a"), TEXT("First PNG path (reference)."));
				B.String(TEXT("b"), TEXT("Second PNG path (candidate)."));
				B.Number(TEXT("tolerance"), TEXT("Per-channel difference that counts as different (default 8)."));
				B.String(TEXT("out"), TEXT("Optional diff PNG output path."));
				B.Required({TEXT("a"), TEXT("b")});
			},
			[](const TSharedPtr<FJsonObject>& Args) -> FMcpResult
			{
#if WITH_EDITOR
				FString PathA, PathB, OutPath;
				Args->TryGetStringField(TEXT("a"), PathA);
				Args->TryGetStringField(TEXT("b"), PathB);
				Args->TryGetStringField(TEXT("out"), OutPath);
				double Tol = 8.0;
				Args->TryGetNumberField(TEXT("tolerance"), Tol);
				Tol = FMath::Max(0.0, Tol);

				TArray<FColor> A, B;
				int32 AW = 0, AH = 0, BW = 0, BH = 0;
				FString Err;
				if (!DecodePngFile(PathA, A, AW, AH, Err))
				{
					return FMcpResult::Error(TEXT("BAD_IMAGE_A"), Err);
				}
				if (!DecodePngFile(PathB, B, BW, BH, Err))
				{
					return FMcpResult::Error(TEXT("BAD_IMAGE_B"), Err);
				}
				const bool bResized = (AW != BW || AH != BH);
				if (bResized)
				{
					TArray<FColor> Resized;
					FImageUtils::ImageResize(BW, BH, B, AW, AH, Resized, /*bResizeSRGBinLinearSpace*/ false, /*bForceOpaqueOutput*/ true);
					B = MoveTemp(Resized);
				}
				const int64 Count = static_cast<int64>(AW) * AH;
				double SumAbs = 0.0, SumLuma = 0.0;
				int32 MaxDiff = 0;
				int64 OverTol = 0;
				TArray<uint8> DiffBytes;
				if (!OutPath.IsEmpty()) DiffBytes.Reserve(static_cast<int32>(Count) * 4);
				for (int64 i = 0; i < Count; ++i)
				{
					const FColor& CA = A[i];
					const FColor& CB = B[i];
					const int32 DR = FMath::Abs(static_cast<int32>(CA.R) - CB.R);
					const int32 DG = FMath::Abs(static_cast<int32>(CA.G) - CB.G);
					const int32 DB = FMath::Abs(static_cast<int32>(CA.B) - CB.B);
					const int32 DMax = FMath::Max3(DR, DG, DB);
					MaxDiff = FMath::Max(MaxDiff, DMax);
					SumAbs += (DR + DG + DB) / 3.0;
					SumLuma += 0.2126 * DR + 0.7152 * DG + 0.0722 * DB;
					if (DMax > Tol) ++OverTol;
					if (DiffBytes.Num() < static_cast<int32>(Count) * 4)
					{
						// BGRA order, alpha 255.
						DiffBytes.Add(static_cast<uint8>(FMath::Min(DB * 4, 255)));
						DiffBytes.Add(static_cast<uint8>(FMath::Min(DG * 4, 255)));
						DiffBytes.Add(static_cast<uint8>(FMath::Min(DR * 4, 255)));
						DiffBytes.Add(255);
					}
				}
				auto Data = MakeShared<FJsonObject>();
				Data->SetNumberField(TEXT("width"), AW);
				Data->SetNumberField(TEXT("height"), AH);
				Data->SetBoolField(TEXT("resizedSecond"), bResized);
				Data->SetNumberField(TEXT("tolerance"), Tol);
				Data->SetNumberField(TEXT("meanAbsDiff"), FMath::RoundToDouble(SumAbs / FMath::Max<int64>(1, Count) * 100.0) / 100.0);
				Data->SetNumberField(TEXT("meanLumaDiff"), FMath::RoundToDouble(SumLuma / FMath::Max<int64>(1, Count) * 100.0) / 100.0);
				Data->SetNumberField(TEXT("maxDiff"), MaxDiff);
				Data->SetNumberField(TEXT("overTolerancePercent"),
					FMath::RoundToDouble(10000.0 * static_cast<double>(OverTol) / FMath::Max<int64>(1, Count)) / 100.0);
				Data->SetBoolField(TEXT("identical"), MaxDiff == 0);
				if (!OutPath.IsEmpty())
				{
					TArray<FColor> DiffColors;
					DiffColors.SetNumUninitialized(static_cast<int32>(Count));
					FMemory::Memcpy(DiffColors.GetData(), DiffBytes.GetData(), DiffBytes.Num());
					TArray<uint8> Png;
					if (EncodePngLocal(DiffColors, AW, AH, Png) && FFileHelper::SaveArrayToFile(Png, *OutPath))
					{
						Data->SetStringField(TEXT("diffFile"), FPaths::ConvertRelativePathToFull(OutPath));
					}
				}
				return FMcpResult::Ok(Data, FString::Printf(TEXT("mean abs diff %.2f, max %d, %.2f%% over tolerance"),
					SumAbs / FMath::Max<int64>(1, Count), MaxDiff, 100.0 * static_cast<double>(OverTol) / FMath::Max<int64>(1, Count)));
#else
				return FMcpResult::Error(TEXT("NOT_IMPLEMENTED"), TEXT("runtime tools require an editor build"));
#endif
			});
	}
}
