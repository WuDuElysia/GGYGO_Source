/**
 * @file GGYGOPlayerInput.cpp
 * @brief 从真实 Native 输入观察生成原始会话事实，并按签发顺序同步交付。
 */
#include "Input/GGYGOPlayerInput.h"

#include "Input/GGYGOMovementInputOriginResource.h"
#include "Player/GGYGOLocalPlayer.h"

#include "Components/InputComponent.h"
#include "CoreGlobals.h"
#include "EnhancedActionKeyMapping.h"
#include "EnhancedInputSubsystems.h"
#include "Engine/GameViewportClient.h"
#include "Engine/LocalPlayer.h"
#include "Framework/Application/IInputProcessor.h"
#include "Framework/Application/SlateApplication.h"
#include "Framework/Application/SlateUser.h"
#include "GameFramework/InputDeviceLibrary.h"
#include "GameFramework/Pawn.h"
#include "GameFramework/PlayerController.h"
#include "GenericPlatform/GenericPlatformInputDeviceMapper.h"
#include "Input/Events.h"
#include "InputAction.h"
#include "InputModifiers.h"
#include "InputTriggers.h"
#include "Misc/ScopeExit.h"
#include "UObject/Class.h"
#include "UserSettings/EnhancedInputUserSettings.h"
#include "Widgets/SViewport.h"
#include "Widgets/SWindow.h"

DEFINE_LOG_CATEGORY_STATIC(LogGGYGOMovementInput, Log, All);

/** 只保原评价来源及完成结果；消费方持有时保留，原 Source/Session 仍须在查询时核验。 */
struct FGGYGOMovementInputEvaluationProof
{
	FGGYGOMovementInputSessionIdentity Session;
	uint64 EvaluationSerial = 0;
	EGGYGOMovementInputEvaluationState State = EGGYGOMovementInputEvaluationState::Waiting;
	FString FailureReason;
};

FGGYGOMovementInputSessionIdentity FGGYGOMovementInputEvaluationToken::GetSourceSession() const
{
	return Proof.IsValid() ? Proof->Session : FGGYGOMovementInputSessionIdentity{};
}

namespace
{
	uint8 RequiredAxes(const FKey& Key)
	{
		return Key.IsAxis3D() ? 0b111 : Key.IsAxis2D() ? 0b011 : 0b001;
	}

	bool IsKeyboardDigitalKey(const FKey& Key)
	{
		return Key.IsValid() && Key.IsDigital() && !Key.IsGamepadKey() && !Key.IsMouseButton() && !Key.IsTouch();
	}

	bool IsConnectedInputDeviceForUser(FInputDeviceId Device, FPlatformUserId User)
	{
		return Device.IsValid() && User.IsValid() && UInputDeviceLibrary::GetUserForInputDevice(Device) == User
			&& UInputDeviceLibrary::GetInputDeviceConnectionState(Device) == EInputDeviceConnectionState::Connected;
	}

	bool IsActiveKeyBindingWindow(const FSlateApplication& Slate, const TSharedPtr<SWindow>& Window)
	{
		const TSharedPtr<FGenericWindow> NativeWindow = Window ? Window->GetNativeWindow() : nullptr;
		return NativeWindow && Slate.IsActive() && Window->IsActive() && NativeWindow->IsForegroundWindow();
	}
}

/** 只接续同一视口、菜单和键盘用户之间的物理观察。观察器始终让 Slate 正常分发事件。 */
struct UGGYGOPlayerInput::FKeyBindingMenuObservation final
	: IInputProcessor, TSharedFromThis<FKeyBindingMenuObservation>
{
	enum class EPhase : uint8 { AwaitingFocus, Entering, Menu, Closing, Finished };

	FKeyBindingMenuObservation(UGGYGOPlayerInput& InProducer, const UEnhancedInputUserSettings& InSettings,
		const TSharedRef<SWidget>& InMenu, const TSharedRef<SViewport>& InViewport, const TSharedRef<SWindow>& InWindow,
		int32 InSlateUser, FPlatformUserId InPlatformUser, FInputDeviceId InKeyboardDevice)
		: Producer(&InProducer), Settings(&InSettings), Menu(InMenu), Viewport(InViewport), Window(InWindow),
		  SlateUser(InSlateUser), PlatformUser(InPlatformUser), KeyboardDevice(InKeyboardDevice)
	{
	}

	bool Start()
	{
		FSlateApplication& Slate = FSlateApplication::Get();
		const TSharedRef<FKeyBindingMenuObservation> Self = AsShared();
		// 先于可能消费按键的处理器观察，返回 false 保留原 Slate 路由。
		if (!Slate.RegisterInputPreProcessor(Self, FInputPreprocessorRegistrationKey{EInputPreProcessorType::Overlay, 0}))
		{
			return false;
		}
		FocusHandle = Slate.OnFocusChanging().AddSP(Self, &FKeyBindingMenuObservation::OnFocusChanging);
		WindowHandle = Window.Pin()->GetOnWindowDeactivatedEvent().AddSP(Self, &FKeyBindingMenuObservation::OnWindowDeactivated);
		IPlatformInputDeviceMapper& Mapper = IPlatformInputDeviceMapper::Get();
		ConnectionHandle = Mapper.GetOnInputDeviceConnectionChange().AddSP(Self, &FKeyBindingMenuObservation::OnConnectionChanged);
		PairingHandle = Mapper.GetOnInputDevicePairingChange().AddSP(Self, &FKeyBindingMenuObservation::OnPairingChanged);
		return true;
	}

	FInputDeviceId ConsumeViewportFocusFlush()
	{
		if (Phase != EPhase::Entering || !IsOriginalWindowActive()
			|| FSlateApplication::Get().GetUserFocusedWidget(SlateUser) != Menu.Pin() || !GetOriginalProducer()
			|| !IsConnectedInputDeviceForUser(KeyboardDevice, PlatformUser))
		{
			return INPUTDEVICEID_NONE;
		}
		// SetUserFocus 先提交新焦点，随后才通知旧 SViewport::OnFocusLost。只消费这一条转换。
		Phase = EPhase::Menu;
		return KeyboardDevice;
	}

	// 连续切页时 GameOnly 只排入 Slate 操作，原视口尚未接到焦点。沿用同一键盘观察，
	// 仅接受原菜单仍持有焦点且同一玩家、窗口和设备都连续的交接。
	bool TransferClosingMenu(const UEnhancedInputUserSettings& InSettings, const TSharedRef<SWidget>& NewMenu)
	{
		const TSharedPtr<SWidget> Previous = Menu.Pin();
		if (Phase != EPhase::Closing || Settings.Get() != &InSettings || !Previous
			|| !GetOriginalProducer() || !IsOriginalWindowActive()
			|| !IsConnectedInputDeviceForUser(KeyboardDevice, PlatformUser)
			|| (!Previous->HasUserFocus(SlateUser).IsSet() && !Previous->HasUserFocusedDescendants(SlateUser)))
		{
			return false;
		}
		Menu = NewMenu;
		Phase = EPhase::Menu;
		return true;
	}

	void BeginClose(const SWidget& ClosingMenu)
	{
		if (Phase == EPhase::Menu && Menu.Pin().Get() == &ClosingMenu)
		{
			Phase = EPhase::Closing;
		}
	}

	void Finish(FName GapReason = NAME_None)
	{
		if (Phase == EPhase::Finished) { return; }
		const TSharedRef<FKeyBindingMenuObservation> Self = AsShared();
		Phase = EPhase::Finished;
		if (FSlateApplication::IsInitialized())
		{
			FSlateApplication& Slate = FSlateApplication::Get();
			Slate.OnFocusChanging().Remove(FocusHandle);
			Slate.UnregisterInputPreProcessor(Self);
		}
		if (const TSharedPtr<SWindow> OriginalWindow = Window.Pin())
		{
			OriginalWindow->GetOnWindowDeactivatedEvent().Remove(WindowHandle);
		}
		IPlatformInputDeviceMapper& Mapper = IPlatformInputDeviceMapper::Get();
		Mapper.GetOnInputDeviceConnectionChange().Remove(ConnectionHandle);
		Mapper.GetOnInputDevicePairingChange().Remove(PairingHandle);
		if (UGGYGOPlayerInput* Input = Producer.Get(); Input && Input->KeyBindingMenuObservation.Get() == this)
		{
			Input->KeyBindingMenuObservation.Reset();
			if (!GapReason.IsNone())
			{
				Input->InvalidatePhysicalInputObservations(GapReason);
				Input->EstablishMovementReleaseBarrier(GapReason);
			}
		}
	}

	void Tick(float, FSlateApplication& Slate, TSharedRef<ICursor>) override
	{
		// 关闭先移除菜单，再由原 GameOnly Slate 操作归还焦点，观察覆盖这一小段。
		if (!Window.IsValid() || !Viewport.IsValid() || (Phase != EPhase::Closing && !Menu.IsValid()))
		{
			Finish(TEXT("KeyBindingMenuFocusGap"));
		}
		else if (Phase == EPhase::Closing && Slate.GetUserFocusedWidget(SlateUser) == Viewport.Pin())
		{
			const bool bContinuous = IsOriginalWindowActive() && GetOriginalProducer()
				&& IsConnectedInputDeviceForUser(KeyboardDevice, PlatformUser);
			Finish(bContinuous ? NAME_None : FName(TEXT("KeyBindingMenuInputGap")));
		}
		else if (Phase == EPhase::Entering && Slate.GetUserFocusedWidget(SlateUser) == Menu.Pin())
		{
			Phase = EPhase::Menu;
		}
	}

	bool HandleKeyDownEvent(FSlateApplication& Slate, const FKeyEvent& KeyEvent) override
	{
		ObserveKey(Slate, KeyEvent, KeyEvent.IsRepeat() ? IE_Repeat : IE_Pressed);
		return false;
	}

	bool HandleKeyUpEvent(FSlateApplication& Slate, const FKeyEvent& KeyEvent) override
	{
		ObserveKey(Slate, KeyEvent, IE_Released);
		return false;
	}

private:
	bool IsOriginalWindowActive() const
	{
		return FSlateApplication::IsInitialized() && IsActiveKeyBindingWindow(FSlateApplication::Get(), Window.Pin());
	}

	UGGYGOPlayerInput* GetOriginalProducer() const
	{
		UGGYGOPlayerInput* Input = Producer.Get();
		const UEnhancedInputUserSettings* OriginalSettings = Settings.Get();
		const UGGYGOLocalPlayer* LocalPlayer = Input && OriginalSettings
			? Input->FindKeyBindingMenuLocalPlayer(*OriginalSettings) : nullptr;
		return LocalPlayer && LocalPlayer->GetPlatformUserId() == PlatformUser ? Input : nullptr;
	}

	void ObserveKey(FSlateApplication& Slate, const FKeyEvent& KeyEvent, EInputEvent Event)
	{
		if (Phase == EPhase::Finished || KeyEvent.GetUserIndex() != SlateUser || !IsKeyboardDigitalKey(KeyEvent.GetKey()))
		{
			return;
		}
		if (Phase == EPhase::AwaitingFocus || Phase == EPhase::Entering)
		{
			// 原生焦点交接还没完成。若此时穿插键盘事件，本次不延续旧证明。
			Finish(TEXT("KeyBindingMenuFocusGap"));
			return;
		}
		UGGYGOPlayerInput* Input = GetOriginalProducer();
		if (!Input || !IsOriginalWindowActive() || KeyEvent.GetInputDeviceId() != KeyboardDevice
			|| !IsConnectedInputDeviceForUser(KeyboardDevice, PlatformUser))
		{
			Finish(TEXT("KeyBindingMenuInputGap"));
			return;
		}
		if (Phase == EPhase::Closing && Slate.GetUserFocusedWidget(SlateUser) == Viewport.Pin())
		{
			Finish();
			return; // 原视口已接管，本事件由原生 PlayerInput 处理。
		}
		Input->ObserveKeyBindingMenuKey(KeyEvent, Event);
	}

	void OnFocusChanging(const FFocusEvent& Event, const FWeakWidgetPath& PreviousPath,
		const TSharedPtr<SWidget>& Previous, const FWidgetPath& NextPath, const TSharedPtr<SWidget>& Next)
	{
		if (Event.GetUser() != SlateUser) { return; }
		const TSharedPtr<SWindow> OriginalWindow = Window.Pin();
		const TSharedPtr<SWidget> OriginalMenu = Menu.Pin();
		const bool bNextInWindow = NextPath.IsValid() && NextPath.GetWindow() == OriginalWindow;
		if (Phase == EPhase::AwaitingFocus && Event.GetCause() == EFocusCause::SetDirectly
			&& OriginalMenu && Next == OriginalMenu && Previous == Viewport.Pin() && PreviousPath.Window.Pin() == OriginalWindow
			&& bNextInWindow && IsOriginalWindowActive())
		{
			Phase = EPhase::Entering;
			return;
		}
		if ((Phase == EPhase::Menu || Phase == EPhase::Closing) && OriginalMenu && bNextInWindow
			&& NextPath.ContainsWidget(OriginalMenu.Get()))
		{
			return;
		}
		if (Phase == EPhase::Closing && (!NextPath.IsValid() || (bNextInWindow && Next == Viewport.Pin())))
		{
			return;
		}
		Finish(TEXT("KeyBindingMenuFocusGap"));
	}

	void OnWindowDeactivated()
	{
		Finish(TEXT("KeyBindingMenuFocusGap"));
	}

	void OnConnectionChanged(EInputDeviceConnectionState State, FPlatformUserId User, FInputDeviceId Device)
	{
		if (Device == KeyboardDevice && (State != EInputDeviceConnectionState::Connected || User != PlatformUser))
		{
			Finish(TEXT("KeyBindingMenuDeviceGap"));
		}
	}

	void OnPairingChanged(FInputDeviceId Device, FPlatformUserId NewUser, FPlatformUserId)
	{
		if (Device == KeyboardDevice && NewUser != PlatformUser)
		{
			Finish(TEXT("KeyBindingMenuDeviceGap"));
		}
	}

	TWeakObjectPtr<UGGYGOPlayerInput> Producer;
	TWeakObjectPtr<const UEnhancedInputUserSettings> Settings;
	TWeakPtr<SWidget> Menu;
	TWeakPtr<SViewport> Viewport;
	TWeakPtr<SWindow> Window;
	int32 SlateUser;
	FPlatformUserId PlatformUser;
	FInputDeviceId KeyboardDevice;
	EPhase Phase = EPhase::AwaitingFocus;
	FDelegateHandle FocusHandle;
	FDelegateHandle WindowHandle;
	FDelegateHandle ConnectionHandle;
	FDelegateHandle PairingHandle;
};

void UGGYGOPlayerInput::PostInitProperties()
{
	const bool bWasTemplate = IsTemplate();
	const TWeakObjectPtr<UGGYGOPlayerInput> OriginalProducer(this);
	const TWeakObjectPtr<APlayerController> OriginalController(Cast<APlayerController>(GetOuter()));
	TWeakObjectPtr<ULocalPlayer> OriginalLocalPlayer;
	TWeakObjectPtr<UGGYGOMovementInputOriginResource> OriginalResource;
	if (!bWasTemplate && OriginalController.IsValid() && !OriginalController->IsTemplate()
		&& !OriginalController->IsActorBeingDestroyed())
	{
		OriginalLocalPlayer = OriginalController->GetLocalPlayer();
		if (UGGYGOLocalPlayer* Host = Cast<UGGYGOLocalPlayer>(OriginalLocalPlayer.Get()))
		{
			if (!Host->IsTemplate())
			{
				OriginalResource = Host->GetMovementInputOriginResource();
			}
		}
	}
	const FString OriginalContext = FString::Printf(
		TEXT("Construction=%s Class=%s Controller=%s LocalPlayer=%s Resource=%s"),
		*GetPathNameSafe(this), *GetPathNameSafe(GetClass()), *GetPathNameSafe(OriginalController.Get()),
		*GetPathNameSafe(OriginalLocalPlayer.Get()), *GetPathNameSafe(OriginalResource.Get()));

	Super::PostInitProperties();
	if (bWasTemplate)
	{
		return;
	}
	const auto Reject = [&](FName Reason, const FString& Detail)
	{
		const FString Error = FString::Printf(TEXT("%s: %s"), *OriginalContext, *Detail);
		if (UGGYGOPlayerInput* Producer = OriginalProducer.Get())
		{
			Producer->ReportOnce(Reason, Error);
		}
		else
		{
			// The original object is no longer usable; diagnostics use only captured values.
			UE_LOG(LogGGYGOMovementInput, Warning, TEXT("[Input.OriginConstruction] %s Reason=%s"),
				*Error, *Reason.ToString());
		}
	};
	UGGYGOPlayerInput* const Producer = OriginalProducer.Get();
	if (!Producer)
	{
		Reject(TEXT("ProducerLostDuringPostInit"), TEXT("Native Super invalidated the original producer; construction cannot be registered."));
		return;
	}
	if (Producer->IsTemplate())
	{
		return;
	}
	APlayerController* const Controller = OriginalController.Get();
	if (!Controller || Controller->IsTemplate() || Controller->IsActorBeingDestroyed()
		|| Producer->GetOuter() != Controller
		|| !OriginalLocalPlayer.HasSameIndexAndSerialNumber(TWeakObjectPtr<ULocalPlayer>(Controller->GetLocalPlayer())))
	{
		Reject(TEXT("PostInitOriginalControllerChanged"), TEXT("The original Controller/LocalPlayer/Outer relationship is invalid or changed; no successor is adopted."));
		return;
	}
	if (OriginalLocalPlayer.IsExplicitlyNull())
	{
		// Native creation before SetPlayer, or a nonlocal Controller, does not request qualification.
		return;
	}
	UGGYGOLocalPlayer* const Host = Cast<UGGYGOLocalPlayer>(OriginalLocalPlayer.Get());
	if (!IsValid(Host) || Host->IsTemplate() || Host->PlayerController != Controller
		|| !OriginalResource.IsValid() || OriginalResource->IsTemplate() || OriginalResource->GetOuter() != Host
		|| !OriginalResource.HasSameIndexAndSerialNumber(
			TWeakObjectPtr<UGGYGOMovementInputOriginResource>(Host->GetMovementInputOriginResource())))
	{
		Reject(TEXT("PostInitOriginalResourceUnavailable"), TEXT("Real PlayerAdded did not retain the original valid resource/host relationship; this producer cannot create or replace one."));
		return;
	}
	FString Error;
	if (!OriginalResource->RecordNativeCreatedProducer(Controller, Producer, Error))
	{
		Reject(TEXT("NativeConstructionRecordRejected"), Error);
		return;
	}
	// This is a witness, not qualification consumption. D9 alone completes/closes its original ticket.
}

void UGGYGOMovementInputRouteObserver::Initialize(UEnhancedInputLocalPlayerSubsystem* Subsystem, APawn* Pawn,
	const FGGYGOMovementInputSessionIdentity& Session)
{
	check(OriginalSession.SessionSerial == 0);
	OriginalSubsystem = Subsystem;
	OriginalPawn = Pawn;
	OriginalSession = Session;
	Subsystem->ControlMappingsRebuiltDelegate.AddDynamic(this, &ThisClass::OnMappingsRebuilt);
	Pawn->ReceiveControllerChangedDelegate.AddDynamic(this, &ThisClass::OnControllerChanged);
	Pawn->OnEndPlay.AddDynamic(this, &ThisClass::OnPawnEndPlay);
}

void UGGYGOMovementInputRouteObserver::Detach()
{
	if (UEnhancedInputLocalPlayerSubsystem* Subsystem = OriginalSubsystem.Get())
	{
		Subsystem->ControlMappingsRebuiltDelegate.RemoveDynamic(this, &ThisClass::OnMappingsRebuilt);
	}
	if (APawn* Pawn = OriginalPawn.Get())
	{
		Pawn->ReceiveControllerChangedDelegate.RemoveDynamic(this, &ThisClass::OnControllerChanged);
		Pawn->OnEndPlay.RemoveDynamic(this, &ThisClass::OnPawnEndPlay);
	}
	// Retain the original identity for callbacks already copied by native multicast dispatch.
	OriginalSubsystem.Reset();
	OriginalPawn.Reset();
}

void UGGYGOMovementInputRouteObserver::OnMappingsRebuilt()
{
	if (UGGYGOPlayerInput* Producer = Cast<UGGYGOPlayerInput>(OriginalSession.Producer.Get()))
	{
		Producer->EndMovementInputSession(OriginalSession, TEXT("NativeMappingsRebuilt"));
	}
}

void UGGYGOMovementInputRouteObserver::OnControllerChanged(APawn* Pawn, AController* OldController, AController* NewController)
{
	if (UGGYGOPlayerInput* Producer = Cast<UGGYGOPlayerInput>(OriginalSession.Producer.Get()))
	{
		Producer->EndMovementInputSession(OriginalSession, TEXT("ControllerChanged"));
	}
}

void UGGYGOMovementInputRouteObserver::OnPawnEndPlay(AActor* Actor, EEndPlayReason::Type EndPlayReason)
{
	if (UGGYGOPlayerInput* Producer = Cast<UGGYGOPlayerInput>(OriginalSession.Producer.Get()))
	{
		Producer->EndMovementInputSession(OriginalSession, TEXT("PawnEndPlay"));
	}
}

bool UGGYGOPlayerInput::FRouteMapping::Matches(const FRouteMapping& Other) const
{
	if (Key != Other.Key || Objects.Num() != Other.Objects.Num()
		|| MappingModifierCount != Other.MappingModifierCount || MappingTriggerCount != Other.MappingTriggerCount
		|| ActionModifierCount != Other.ActionModifierCount || ActionTriggerCount != Other.ActionTriggerCount)
	{
		return false;
	}
	for (int32 Index = 0; Index < Objects.Num(); ++Index)
	{
		if (!Objects[Index].IsValid() || !Objects[Index].HasSameIndexAndSerialNumber(Other.Objects[Index]))
		{
			return false;
		}
	}
	return true;
}

FString UGGYGOPlayerInput::MakeError(const FString& Reason) const
{
	return FString::Printf(TEXT("[Input.MovementSource] PlayerInput=%s Controller=%s Pawn=%s Component=%s Action=%s: %s"),
		*GetPathNameSafe(this), *GetPathNameSafe(GetOuter()), *GetPathNameSafe(SessionPawn.Get()),
		*GetPathNameSafe(SessionComponent.Get()), *GetPathNameSafe(SessionAction.Get()), *Reason);
}

void UGGYGOPlayerInput::ReportOnce(FName Reason, const FString& Detail)
{
	if (!ReportedReasons.Contains(Reason))
	{
		ReportedReasons.Add(Reason);
		UE_LOG(LogGGYGOMovementInput, Warning, TEXT("%s Reason=%s"), *MakeError(Detail), *Reason.ToString());
	}
}

bool UGGYGOPlayerInput::AllocateSerial(uint64& Counter, uint64& OutSerial)
{
	OutSerial = 0;
	if (bSerialExhausted || Counter == MAX_uint64)
	{
		bSerialExhausted = true;
		ReportOnce(TEXT("SerialExhausted"), TEXT("Source serial exhausted; this producer cannot issue further identities."));
		return false;
	}
	OutSerial = ++Counter;
	return true;
}

bool UGGYGOPlayerInput::ReadRoute(const UInputAction* Action, TArray<FRouteMapping>& OutMappings, FString& OutError) const
{
	OutMappings.Reset();
	if (!IsValid(Action) || Action->ValueType != EInputActionValueType::Axis2D)
	{
		OutError = MakeError(FString::Printf(TEXT("Movement Action=%s must be a valid Axis2D action."), *GetPathNameSafe(Action)));
		return false;
	}
	for (const FEnhancedActionKeyMapping& Mapping : GetEnhancedActionMappingsView())
	{
		if (Mapping.Action != Action)
		{
			continue;
		}
		FRouteMapping Route;
		Route.Key = Mapping.Key.GetVirtualKey();
		Route.MappingModifierCount = Mapping.Modifiers.Num();
		Route.MappingTriggerCount = Mapping.Triggers.Num();
		Route.ActionModifierCount = Action->Modifiers.Num();
		Route.ActionTriggerCount = Action->Triggers.Num();
		// AnyKey substitution, touch/gesture and relative mouse motion do not expose a
		// complete physical held/release sequence through this InputKey extension point.
		if (!Route.Key.IsValid() || Route.Key == EKeys::AnyKey || Route.Key.IsTouch()
			|| Route.Key.IsGesture() || (Route.Key.GetMenuCategory() == EKeys::NAME_MouseCategory && !Route.Key.IsMouseButton()))
		{
			OutMappings.Reset();
			OutError = MakeError(FString::Printf(TEXT("Action=%s has unsupported physical source Key=%s."),
				*GetPathNameSafe(Action), *Route.Key.ToString()));
			return false;
		}
		auto AppendObjects = [&Route](const auto& Objects)
		{
			for (const auto& Object : Objects)
			{
				if (!IsValid(Object.Get()))
				{
					return false;
				}
				Route.Objects.Add(Object.Get());
			}
			return true;
		};
		if (!AppendObjects(Mapping.Modifiers) || !AppendObjects(Mapping.Triggers)
			|| !AppendObjects(Action->Modifiers) || !AppendObjects(Action->Triggers))
		{
			OutMappings.Reset();
			OutError = MakeError(FString::Printf(TEXT("Action=%s Key=%s has an invalid modifier/trigger dependency."),
				*GetPathNameSafe(Action), *Route.Key.ToString()));
			return false;
		}
		OutMappings.Add(MoveTemp(Route));
	}
	if (OutMappings.IsEmpty())
	{
		OutError = MakeError(FString::Printf(TEXT("Action=%s has no actual enhanced mappings."), *GetPathNameSafe(Action)));
		return false;
	}
	OutError.Reset();
	return true;
}

bool UGGYGOPlayerInput::IsCurrentSession(const FGGYGOMovementInputSessionIdentity& Session) const
{
	// CurrentSession was issued by this object. Weak identity comparison still works
	// during destruction, when weak Get() may already be null but cleanup is required.
	return Session.SessionSerial != 0 && Session == CurrentSession;
}

bool UGGYGOPlayerInput::ValidateCurrentRoute(FString& OutError) const
{
	const APawn* Pawn = SessionPawn.Get();
	const APlayerController* Controller = GetOuterAPlayerController();
	const ULocalPlayer* LocalPlayer = Controller ? Controller->GetLocalPlayer() : nullptr;
	if (bEndingInput || bInsideFlush || bSerialExhausted || !IsValid(Controller) || Controller->PlayerInput != this
		|| !IsValid(Pawn) || Controller->IsActorBeingDestroyed() || Pawn->IsActorBeingDestroyed()
		|| Controller->GetPawn() != Pawn || Pawn->GetController() != Controller
		|| !Pawn->IsLocallyControlled() || !Pawn->InputEnabled() || Pawn->IsMoveInputIgnored()
		|| !SessionComponent.IsValid() || Pawn->InputComponent != SessionComponent.Get()
		|| !IsValid(LocalPlayer) || !SessionSubsystem.IsValid()
		|| LocalPlayer->GetSubsystem<UEnhancedInputLocalPlayerSubsystem>() != SessionSubsystem.Get()
		|| SessionSubsystem->GetPlayerInput() != this
		|| (ReceiverBinding.ConsumerBindingSerial != 0 && (!FactReceiver.IsBound() || !ReceiverBinding.Consumer.IsValid())))
	{
		OutError = MakeError(TEXT("Original Pawn/Controller/PlayerInput/InputComponent route is no longer available for movement."));
		return false;
	}
	if (!ValidateOriginalOrigin(OutError))
	{
		return false;
	}
	TArray<FRouteMapping> ActualMappings;
	if (!ReadRoute(SessionAction.Get(), ActualMappings, OutError))
	{
		return false;
	}
	if (ActualMappings.Num() != RouteMappings.Num())
	{
		OutError = MakeError(TEXT("Actual movement mapping count changed."));
		return false;
	}
	for (int32 Index = 0; Index < RouteMappings.Num(); ++Index)
	{
		if (!RouteMappings[Index].Matches(ActualMappings[Index]))
		{
			OutError = MakeError(FString::Printf(TEXT("Actual movement mapping/dependency changed at Key=%s."),
				*RouteMappings[Index].Key.ToString()));
			return false;
		}
	}
	OutError.Reset();
	return true;
}

TWeakObjectPtr<UGGYGOMovementInputOriginResource> UGGYGOPlayerInput::SnapshotOriginForCleanup() const
{
	if (!ProducerOriginResource.IsExplicitlyNull())
	{
		return ProducerOriginResource;
	}
	// Before any session, capture only this lifecycle entry's host for exact retirement.
	// Retaining ownership still requires an authenticated Cold query; this grants no qualification.
	const APlayerController* Controller = Cast<APlayerController>(GetOuter());
	if (!Controller || Controller->PlayerInput != this)
	{
		// Native construction/key-map initialization precedes registration and slot assignment.
		return {};
	}
	const UGGYGOLocalPlayer* Host = Controller ? Cast<UGGYGOLocalPlayer>(Controller->GetLocalPlayer()) : nullptr;
	return Host && !Host->IsTemplate()
		? TWeakObjectPtr<UGGYGOMovementInputOriginResource>(Host->GetMovementInputOriginResource())
		: TWeakObjectPtr<UGGYGOMovementInputOriginResource>();
}

void UGGYGOPlayerInput::CollectTravelReleases(TArray<FGGYGOTravelKeyRelease>& OutReleases) const
{
	for (const FPhysicalSource& Source : PhysicalSources)
	{
		if (ReadPhysicalSourceProof(Source) != ESourceProof::Neutral)
		{
			const FMovementSourceObligation* Obligation = FindMovementSourceObligation(Source);
			OutReleases.Add({Source.Key, Source.Device, Obligation && Obligation->bParticipant});
		}
	}
	// 连续转图时，新端可能尚未收到此设备的任何原生事件。
	for (const FMovementSourceObligation& Obligation : MovementSourceObligations)
	{
		if (Obligation.ReleaseAfterObservationRevision.IsSet() && !FindPhysicalSource(Obligation.Key, Obligation.Device))
		{
			OutReleases.Add({Obligation.Key, Obligation.Device, Obligation.bParticipant});
		}
	}
}

void UGGYGOPlayerInput::AdoptTravelReleases(UGGYGOMovementInputOriginResource& Origin, const TArray<FGGYGOTravelKeyRelease>& Releases)
{
	// 只由同一 LocalPlayer 的真实跨图创建票据调用。新对象从 Rearm 开始，无 Cold 权限。
	ProducerOriginResource = &Origin;
	for (const FGGYGOTravelKeyRelease& Release : Releases)
	{
		FMovementSourceObligation* Existing = MovementSourceObligations.FindByPredicate(
			[&Release](const auto& Item) { return Item.Key == Release.Key && Item.Device == Release.Device; });
		if (!Existing)
		{
			Existing = &MovementSourceObligations.AddDefaulted_GetRef();
			Existing->Key = Release.Key;
			Existing->Device = Release.Device;
		}
		Existing->bParticipant |= Release.bMovementParticipant;
		if (!Existing->ReleaseAfterObservationRevision.IsSet())
		{
			// 新生产者的序号从零开始。只有它看到的同键、同设备的真实释放能清除屏障。
			Existing->ReleaseAfterObservationRevision = 0;
			Existing->ReleaseReason = TEXT("WorldTravel");
		}
	}
}

bool UGGYGOPlayerInput::CaptureOriginalOrigin(FString& OutError)
{
	if (ProducerOriginResource.IsExplicitlyNull())
	{
		const TWeakObjectPtr<UGGYGOMovementInputOriginResource> Candidate = SnapshotOriginForCleanup();
		UGGYGOMovementInputOriginResource* Resource = Candidate.Get();
		if (!Resource || Resource->IsTemplate())
		{
			OutError = MakeError(TEXT("Original registered OriginResource is missing or invalid; no qualification is adopted."));
			return false;
		}
		const EGGYGOMovementInputOriginQualification Qualification = Resource->GetQualification(this);
		if (Qualification != EGGYGOMovementInputOriginQualification::Cold)
		{
			OutError = MakeError(FString::Printf(TEXT("OriginResource=%s Qualification=%u: no original Cold observation ownership or cross-producer handoff proof."),
				*GetPathNameSafe(Resource), static_cast<uint32>(Qualification)));
			return false;
		}
		ProducerOriginResource = Candidate;
	}
	return ValidateOriginalOrigin(OutError);
}

bool UGGYGOPlayerInput::ValidateOriginalOrigin(FString& OutError) const
{
	const APlayerController* Controller = Cast<APlayerController>(GetOuter());
	const UGGYGOLocalPlayer* Host = Controller ? Cast<UGGYGOLocalPlayer>(Controller->GetLocalPlayer()) : nullptr;
	const UGGYGOMovementInputOriginResource* Resource = ProducerOriginResource.Get();
	if (!IsValid(Controller) || Controller->IsActorBeingDestroyed() || Controller->PlayerInput != this
		|| !IsValid(Host) || Host->IsTemplate() || Host->PlayerController != Controller
		|| !IsValid(Resource) || Resource->IsTemplate() || Resource->GetOuter() != Host
		|| !ProducerOriginResource.HasSameIndexAndSerialNumber(
			TWeakObjectPtr<UGGYGOMovementInputOriginResource>(Host->GetMovementInputOriginResource())))
	{
		OutError = MakeError(FString::Printf(TEXT("Original OriginResource=%s Controller/LocalPlayer relationship changed; no successor is adopted."),
			*GetPathNameSafe(Resource)));
		return false;
	}
	const EGGYGOMovementInputOriginQualification Qualification = Resource->GetQualification(this);
	if (Qualification == EGGYGOMovementInputOriginQualification::Unavailable
		|| (bSessionInitialClaimPending && Qualification != EGGYGOMovementInputOriginQualification::Cold))
	{
		OutError = MakeError(FString::Printf(TEXT("Original OriginResource=%s Qualification=%u no longer supports the original registration/claim."),
			*GetPathNameSafe(Resource), static_cast<uint32>(Qualification)));
		return false;
	}
	OutError.Reset();
	return true;
}

void UGGYGOPlayerInput::RetireOriginalQualification(FName Reason, bool bEstablishBarrier)
{
	const TWeakObjectPtr<UGGYGOMovementInputOriginResource> OriginalResource = SnapshotOriginForCleanup();
	bSessionInitialClaimPending = false;
	if (bEstablishBarrier)
	{
		EstablishMovementReleaseBarrier(Reason);
	}
	if (!IsTemplate())
	{
		if (UGGYGOMovementInputOriginResource* Resource = OriginalResource.Get())
		{
			if (ProducerOriginResource.IsExplicitlyNull()
				&& Resource->GetQualification(this) == EGGYGOMovementInputOriginQualification::Cold)
			{
				// A registered producer can lose Cold before its first Begin (for example, flush).
				// Retain only that original ownership, so its real release/press can later Rearm.
				ProducerOriginResource = OriginalResource;
			}
			// The resource authenticates this exact producer, even during producer destruction.
			Resource->RetireInitialQualification(this, Reason);
		}
		else if (!OriginalResource.IsExplicitlyNull()
			&& (!bEndingInput || CurrentSession.SessionSerial != 0))
		{
			// 无会话的 BeginDestroy 允许原 Origin 随宿主销毁；运行期及活会话失效仍须诊断。
			ReportOnce(TEXT("OriginalOriginLostDuringRetirement"), TEXT("The captured resource expired; its own lifecycle cleanup owns retirement, no replacement is queried."));
		}
	}
}

const UGGYGOPlayerInput::FPhysicalSource* UGGYGOPlayerInput::FindPhysicalSource(const FKey& Key, FInputDeviceId Device) const
{
	return PhysicalSources.FindByPredicate([&](const FPhysicalSource& Source)
	{
		return Source.Key == Key && Source.Device == Device;
	});
}

UGGYGOPlayerInput::FPhysicalSource& UGGYGOPlayerInput::FindOrAddPhysicalSource(const FKey& Key, FInputDeviceId Device)
{
	if (FPhysicalSource* Existing = PhysicalSources.FindByPredicate([&](const FPhysicalSource& Source)
	{
		return Source.Key == Key && Source.Device == Device;
	}))
	{
		return *Existing;
	}
	FPhysicalSource& Added = PhysicalSources.AddDefaulted_GetRef();
	Added.Key = Key;
	Added.Device = Device;
	return Added;
}

void UGGYGOPlayerInput::RecordDigitalRelease(FPhysicalSource& Source, uint64 Revision)
{
	Source.bDigitalDown = false;
	Source.bUnproven = false;
	Source.LastRealReleaseRevision = Revision;
	Source.LastRealReleaseProofStartRevision = Revision;
	Source.UnprovenReason = NAME_None;
}

const UGGYGOPlayerInput::FMovementSourceObligation* UGGYGOPlayerInput::FindMovementSourceObligation(const FPhysicalSource& Source) const
{
	return MovementSourceObligations.FindByPredicate([&](const FMovementSourceObligation& Obligation)
	{
		return Obligation.Key == Source.Key && Obligation.Device == Source.Device;
	});
}

UGGYGOPlayerInput::FMovementSourceObligation& UGGYGOPlayerInput::FindOrAddMovementSourceObligation(const FPhysicalSource& Source)
{
	if (FMovementSourceObligation* Existing = MovementSourceObligations.FindByPredicate([&](const FMovementSourceObligation& Obligation)
	{
		return Obligation.Key == Source.Key && Obligation.Device == Source.Device;
	}))
	{
		return *Existing;
	}
	FMovementSourceObligation& Added = MovementSourceObligations.AddDefaulted_GetRef();
	Added.Key = Source.Key;
	Added.Device = Source.Device;
	return Added;
}

bool UGGYGOPlayerInput::IsMovementReleaseRequired(const FPhysicalSource& Source) const
{
	const FMovementSourceObligation* Obligation = FindMovementSourceObligation(Source);
	return Obligation && Obligation->ReleaseAfterObservationRevision.IsSet()
		&& Source.LastRealReleaseProofStartRevision <= Obligation->ReleaseAfterObservationRevision.GetValue();
}

bool UGGYGOPlayerInput::HasParticipatingMovementSources() const
{
	return MovementSourceObligations.ContainsByPredicate([](const FMovementSourceObligation& Obligation) { return Obligation.bParticipant; });
}

UGGYGOPlayerInput::ESourceProof UGGYGOPlayerInput::ReadPhysicalSourceProof(const FPhysicalSource& Source) const
{
	const bool bAnalog = Source.Key.IsAnalog();
	if (!Source.Device.IsValid() || Source.bUnproven || Source.HasNativeReleaseGap()
		|| IsMovementReleaseRequired(Source) || (bAnalog && Source.ObservedAxes != RequiredAxes(Source.Key)))
	{
		return ESourceProof::Unknown;
	}
	const bool bHeld = bAnalog ? Source.RawValue.SizeSquared() > 0 : Source.bDigitalDown;
	return bHeld ? ESourceProof::Held : ESourceProof::Neutral;
}

UGGYGOPlayerInput::ESourceProof UGGYGOPlayerInput::ReadSourceProof() const
{
	bool bAnyParticipant = false;
	bool bAnyHeld = false;
	for (const FMovementSourceObligation& Obligation : MovementSourceObligations)
	{
		if (!Obligation.bParticipant)
		{
			continue;
		}
		bAnyParticipant = true;
		const FPhysicalSource* Source = FindPhysicalSource(Obligation.Key, Obligation.Device);
		const ESourceProof Proof = Source ? ReadPhysicalSourceProof(*Source) : ESourceProof::Unknown;
		if (Proof == ESourceProof::Unknown)
		{
			return ESourceProof::Unknown;
		}
		// Native per-key level is read from its sole owner, never copied into the obligation.
		bAnyHeld |= Proof == ESourceProof::Held;
	}
	return !bAnyParticipant ? ESourceProof::Unknown : bAnyHeld ? ESourceProof::Held : ESourceProof::Neutral;
}

FString UGGYGOPlayerInput::DescribeSourceProof() const
{
	FString Detail;
	for (const FMovementSourceObligation& Obligation : MovementSourceObligations)
	{
		if (!Obligation.bParticipant)
		{
			continue;
		}
		const FPhysicalSource* Source = FindPhysicalSource(Obligation.Key, Obligation.Device);
		if (!Source)
		{
			Detail += FString::Printf(TEXT(" Key=%s Device=%d NativeSourceMissing;"), *Obligation.Key.ToString(), Obligation.Device.GetId());
			continue;
		}
		const bool bMovementReleaseRequired = IsMovementReleaseRequired(*Source);
		const FName Reason = bMovementReleaseRequired && !Obligation.ReleaseReason.IsNone()
			? Obligation.ReleaseReason : Source->UnprovenReason;
		Detail += FString::Printf(TEXT(" Key=%s Device=%d Mapped=%d Held=%d Axes=%u/%u RequiresRelease=%d Unproven=%s NativeGap=%s;"),
			*Source->Key.ToString(), Source->Device.GetId(), IsMappedMovementSource(Source->Key),
			Source->Key.IsAnalog() ? Source->RawValue.SizeSquared() > 0 : Source->bDigitalDown,
			Source->ObservedAxes, RequiredAxes(Source->Key), bMovementReleaseRequired || Source->HasNativeReleaseGap(),
			*Reason.ToString(), *Source->UnprovenReason.ToString());
	}
	return Detail.IsEmpty() ? TEXT(" No actual participating source has a physical proof.") : Detail;
}

bool UGGYGOPlayerInput::IsMappedMovementSource(const FKey& Key) const
{
	return RouteMappings.ContainsByPredicate([&Key](const FRouteMapping& Mapping) { return Mapping.Key == Key; });
}

void UGGYGOPlayerInput::AdoptKnownMovementSources()
{
	// 切图时仍按住的键可能只在目的地图映射到移动。目标端未观察过该键时仍须等待原设备释放。
	for (FMovementSourceObligation& Obligation : MovementSourceObligations)
	{
		if (Obligation.ReleaseAfterObservationRevision.IsSet() && !FindPhysicalSource(Obligation.Key, Obligation.Device)
			&& IsMappedMovementSource(Obligation.Key))
		{
			Obligation.bParticipant = true;
		}
	}
	for (const FPhysicalSource& Source : PhysicalSources)
	{
		if (!IsMappedMovementSource(Source.Key))
		{
			// Retain an old mapping's participant until its exact real release is proved.
			continue;
		}
		FMovementSourceObligation& Obligation = FindOrAddMovementSourceObligation(Source);
		if (!Obligation.bParticipant)
		{
			const bool bHeld = Source.Key.IsAnalog() ? Source.RawValue.SizeSquared() > 0 : Source.bDigitalDown;
			if (bHeld || Source.bUnproven || Source.HasNativeReleaseGap() || IsMovementReleaseRequired(Source) || !Source.Device.IsValid())
			{
				Obligation.ReleaseAfterObservationRevision = ObservationRevision;
				if (Obligation.ReleaseReason.IsNone())
				{
					Obligation.ReleaseReason = !Source.UnprovenReason.IsNone() ? Source.UnprovenReason
						: bHeld ? FName(TEXT("HeldBeforeSession")) : FName(TEXT("ExistingSourceProofGap"));
				}
			}
			Obligation.bParticipant = true;
		}
	}
}

void UGGYGOPlayerInput::EstablishMovementReleaseBarrier(FName Reason, bool bPreserveProvenNeutral)
{
	for (const FPhysicalSource& Source : PhysicalSources)
	{
		// 会话退役可复用同一原生来源的可信中立。仍按住或存在证明缺口时，后继必须再取得真实释放。
		if (bPreserveProvenNeutral && ReadPhysicalSourceProof(Source) == ESourceProof::Neutral)
		{
			continue;
		}
		FMovementSourceObligation& Obligation = FindOrAddMovementSourceObligation(Source);
		Obligation.ReleaseAfterObservationRevision = ObservationRevision;
		Obligation.ReleaseReason = Reason;
	}
}

void UGGYGOPlayerInput::InvalidatePhysicalInputObservations(FName Reason, FInputDeviceId ContinuedKeyboard)
{
	if (PhysicalSources.IsEmpty())
	{
		return;
	}
	uint64 GapRevision = 0;
	const bool bHasRevision = AllocateSerial(ObservationRevision, GapRevision);
	for (FPhysicalSource& Source : PhysicalSources)
	{
		if (bHasRevision && ContinuedKeyboard.IsValid() && Source.Device == ContinuedKeyboard
			&& IsKeyboardDigitalKey(Source.Key) && Source.LastRealReleaseRevision != 0
			&& ReadPhysicalSourceProof(Source) == ESourceProof::Neutral)
		{
			UE_LOG(LogGGYGOMovementInput, Verbose,
				TEXT("[Input.PhysicalObservation] PlayerInput=%s Key=%s Device=%d Reason=KeyBindingMenuNeutralContinued"),
				*GetPathName(), *Source.Key.ToString(), Source.Device.GetId());
			continue;
		}
		// A real native flush loses continuity, not the recorded historical raw level.
		Source.NativeProofGapRevision = bHasRevision ? GapRevision : ObservationRevision;
		Source.bUnproven = true;
		Source.ObservedAxes = 0;
		for (uint64& AxisRevision : Source.AxisObservationRevisions)
		{
			AxisRevision = 0;
		}
		Source.UnprovenReason = Reason;
	}
}

bool UGGYGOPlayerInput::BeginMovementInputSession(APawn* Pawn, UInputComponent* Component, const UInputAction* Action,
	FGGYGOMovementInputSessionIdentity& OutSession, FString& OutError)
{
	OutSession = {};
	if (CurrentSession.SessionSerial != 0 || bEndingInput || bInsideFlush || bSerialExhausted)
	{
		OutError = MakeError(TEXT("An existing session must be ended, or the producer is unavailable."));
		if (CurrentSession.SessionSerial == 0 || bSessionInitialClaimPending)
		{
			RetireOriginalQualification(TEXT("SessionBeginRejected"), true);
		}
		return false;
	}
	if (!CaptureOriginalOrigin(OutError))
	{
		ReportOnce(TEXT("SessionOriginRejected"), OutError);
		RetireOriginalQualification(TEXT("SessionOriginRejected"), true);
		return false;
	}
	const APlayerController* Controller = GetOuterAPlayerController();
	ULocalPlayer* LocalPlayer = Controller ? Controller->GetLocalPlayer() : nullptr;
	UEnhancedInputLocalPlayerSubsystem* Subsystem = LocalPlayer ? LocalPlayer->GetSubsystem<UEnhancedInputLocalPlayerSubsystem>() : nullptr;
	if (!IsValid(Pawn) || !IsValid(Component) || !IsValid(Controller) || Controller->PlayerInput != this
		|| Controller->IsActorBeingDestroyed() || Pawn->IsActorBeingDestroyed()
		|| Controller->GetPawn() != Pawn || Pawn->GetController() != Controller || !Pawn->IsLocallyControlled()
		|| Pawn->InputComponent != Component || !Pawn->InputEnabled() || Pawn->IsMoveInputIgnored()
		|| !IsValid(Subsystem) || Subsystem->GetPlayerInput() != this)
	{
		OutError = MakeError(FString::Printf(TEXT("Cannot prepare original route Pawn=%s Component=%s Action=%s."),
			*GetPathNameSafe(Pawn), *GetPathNameSafe(Component), *GetPathNameSafe(Action)));
		RetireOriginalQualification(TEXT("SessionRouteRejected"), true);
		return false;
	}
	TArray<FRouteMapping> Mappings;
	if (!ReadRoute(Action, Mappings, OutError))
	{
		RetireOriginalQualification(TEXT("SessionMappingsRejected"), true);
		return false;
	}
	uint64 Serial = 0;
	if (!AllocateSerial(LastSessionSerial, Serial))
	{
		OutError = MakeError(TEXT("Session serial cannot be issued."));
		RetireOriginalQualification(TEXT("SessionSerialExhausted"), true);
		return false;
	}
	SessionPawn = Pawn;
	SessionComponent = Component;
	SessionAction = Action;
	SessionSubsystem = Subsystem;
	RouteMappings = MoveTemp(Mappings);
	AdoptKnownMovementSources();
	CurrentSession.Producer = this;
	CurrentSession.SessionSerial = Serial;
	InvalidatePendingMovementInputEvaluation(TEXT("原 Session 已切换，旧在途评价不再有效。"));
	const EGGYGOMovementInputOriginQualification Qualification = ProducerOriginResource->GetQualification(this);
	if (Qualification == EGGYGOMovementInputOriginQualification::Cold)
	{
		CurrentSessionMode = EGGYGOMovementInputSessionMode::Cold;
		if (!ProducerOriginResource->ClaimInitialQualification(this, CurrentSession, OutError))
		{
			EndMovementInputSession(CurrentSession, TEXT("SessionClaimRejected"));
			return false;
		}
		bSessionInitialClaimPending = true;
	}
	else if (Qualification == EGGYGOMovementInputOriginQualification::Rearm)
	{
		CurrentSessionMode = EGGYGOMovementInputSessionMode::Rearm;
	}
	else
	{
		OutError = MakeError(TEXT("Original qualification became unavailable before session claim; no mode is selected."));
		EndMovementInputSession(CurrentSession, TEXT("SessionQualificationLost"));
		return false;
	}
	RouteObserver = NewObject<UGGYGOMovementInputRouteObserver>(this);
	RouteObserver->Initialize(Subsystem, Pawn, CurrentSession);
	PreparedObservationRevision = ObservationRevision;
	ReportedReasons.Reset();
	OutSession = CurrentSession;
	OutError.Reset();
	return true;
}

bool UGGYGOPlayerInput::AttachMovementInputReceiver(const FGGYGOMovementInputSessionIdentity& Session,
	const FGGYGOMovementInputConsumerBindingId& Binding, FGGYGOMovementInputFactDelegate Receiver, FString& OutError)
{
	const TWeakObjectPtr<UGGYGOPlayerInput> OriginalProducer(this);
	const FString OriginalProducerPath = GetPathName();
	if (!IsCurrentSession(Session))
	{
		OutError = MakeError(TEXT("Attach refers to a stale or foreign source session."));
		return false;
	}
	OutError.Reset();
	// A repeated attach cannot replace an installed receiver or tear down its binding.
	if (ReceiverBinding.ConsumerBindingSerial != 0)
	{
		OutError = MakeError(TEXT("The source session already has a receiver."));
		if (bSessionInitialClaimPending)
		{
			RetireOriginalQualification(TEXT("ReceiverAttachRejected"), true);
		}
		return false;
	}
	if (!Binding.Consumer.IsValid() || Binding.ConsumerBindingSerial == 0 || Binding.SourceSession != Session
		|| !Receiver.IsBound() || ObservationRevision != PreparedObservationRevision || !ValidateCurrentRoute(OutError))
	{
		if (OutError.IsEmpty())
		{
			OutError = MakeError(TEXT("Attach binding/delegate invalid or physical observation changed after Begin."));
		}
		EndMovementInputSession(Session, TEXT("AttachRejected"));
		return false;
	}
	ReceiverBinding = Binding;
	FactReceiver = MoveTemp(Receiver);
	if (!Publish(EGGYGOMovementInputFactKind::SessionOpened, 0, NAME_None, Session))
	{
		OutError = FString::Printf(TEXT("[Input.Source] Producer=%s: original session ended or event issuance failed during SessionOpened."), *OriginalProducerPath);
		if (UGGYGOPlayerInput* Producer = OriginalProducer.Get())
		{
			Producer->EndMovementInputSession(Session, TEXT("AttachInterrupted"));
		}
		return false;
	}
	if (ObservationRevision != PreparedObservationRevision || !ValidateCurrentRoute(OutError))
	{
		if (OutError.IsEmpty())
		{
			OutError = MakeError(TEXT("Physical observation changed during SessionOpened callback."));
		}
		EndMovementInputSession(Session, TEXT("AttachInterrupted"));
		return false;
	}
	const ESourceProof Proof = ReadSourceProof();
	bNeutralConfirmed = Proof == ESourceProof::Neutral;
	if (Proof == ESourceProof::Unknown && !HasParticipatingMovementSources())
	{
		// Waiting for the first actual source is neither neutral nor an observation gap.
		OutError.Reset();
		return true;
	}
	const bool bPublished = bNeutralConfirmed
		? Publish(EGGYGOMovementInputFactKind::NeutralConfirmed, 0, NAME_None, Session)
		: Publish(EGGYGOMovementInputFactKind::SourceUnresolved, 0,
			Proof == ESourceProof::Held ? FName(TEXT("HeldAtSessionStart")) : FName(TEXT("SourceProofUnavailable")), Session);
	if (!bPublished)
	{
		OutError = FString::Printf(TEXT("[Input.Source] Producer=%s: original session ended or event issuance failed during initial proof."), *OriginalProducerPath);
		if (UGGYGOPlayerInput* Producer = OriginalProducer.Get())
		{
			Producer->EndMovementInputSession(Session, TEXT("AttachInterrupted"));
		}
		return false;
	}
	OutError.Reset();
	return true;
}

bool UGGYGOPlayerInput::CommitPhysicalRequest(EGGYGOMovementInputStartProof Proof,
	const FGGYGOMovementInputSessionIdentity& ExpectedSession)
{
	const TWeakObjectPtr<UGGYGOPlayerInput> OriginalProducer(this);
	const TWeakObjectPtr<UGGYGOMovementInputOriginResource> OriginalResource = ProducerOriginResource;
	FString Error;
	if (!IsCurrentSession(ExpectedSession) || ActiveRequestSerial != 0)
	{
		return false;
	}
	if ((Proof != EGGYGOMovementInputStartProof::ColdPhysicalPress
		&& Proof != EGGYGOMovementInputStartProof::ReleasedThenPhysicalPress)
		|| !FactReceiver.IsBound() || !ReceiverBinding.Consumer.IsValid())
	{
		ReportOnce(TEXT("PhysicalRequestPreparationRejected"), TEXT("Physical proof/receiver is invalid."));
		EndMovementInputSession(ExpectedSession, TEXT("PhysicalRequestPreparationRejected"));
		return false;
	}
	if (Proof == EGGYGOMovementInputStartProof::ColdPhysicalPress
		&& (!bSessionInitialClaimPending || CurrentSessionMode != EGGYGOMovementInputSessionMode::Cold))
	{
		EndMovementInputSession(ExpectedSession, TEXT("ColdRequestWithoutOriginalClaim"));
		return false;
	}
	FPendingFact Prepared;
	Prepared.Binding = ReceiverBinding;
	Prepared.Receiver = FactReceiver;
	Prepared.Fact.Request.Session = ExpectedSession;
	Prepared.Fact.Kind = EGGYGOMovementInputFactKind::RequestStarted;
	Prepared.Fact.StartProof = Proof;
	Prepared.Fact.SessionMode = EGGYGOMovementInputSessionMode::Invalid;
	if (!AllocateSerial(LastRequestSerial, Prepared.Fact.Request.RequestSerial)
		|| !AllocateSerial(LastEventSerial, Prepared.Fact.EventSerial))
	{
		EndMovementInputSession(ExpectedSession, TEXT("PhysicalRequestSerialExhausted"));
		return false;
	}
	const bool bConsumeOriginalClaim = bSessionInitialClaimPending;
	// Commit the real request before resource consumption. Do not expose it through Get yet.
	ActiveRequestSerial = Prepared.Fact.Request.RequestSerial;
	bRequestSourceUnresolved = true;
	bNeutralConfirmed = false;
	bSessionInitialClaimPending = false;
	if (bConsumeOriginalClaim)
	{
		UGGYGOMovementInputOriginResource* Resource = OriginalResource.Get();
		if (!Resource || !Resource->ConsumeInitialQualification(Prepared.Fact.Request, Error))
		{
			if (UGGYGOPlayerInput* Producer = OriginalProducer.Get())
			{
				Producer->ReportOnce(TEXT("InitialQualificationConsumptionRejected"), Error.IsEmpty()
					? TEXT("Original resource expired after actual request issuance; Started is not published.") : Error);
				Producer->EndMovementInputSession(ExpectedSession, TEXT("InitialQualificationConsumptionRejected"));
			}
			return false;
		}
	}
	// The caller's route qualification covers this uninterrupted commit. Successful
	// resource consumption only changes its one-shot stage; it cannot reenter this source.
	bRequestSourceUnresolved = false;
	// Queue only the prepared original fact after successful consumption, before any callout.
	PendingFacts.Add(MoveTemp(Prepared));
	DeliverPendingFacts();
	UGGYGOPlayerInput* Producer = OriginalProducer.Get();
	return Producer && !Producer->bEndingInput && Producer->IsCurrentSession(ExpectedSession);
}

bool UGGYGOPlayerInput::Publish(EGGYGOMovementInputFactKind Kind, uint64 RequestSerial, FName Reason,
	const FGGYGOMovementInputSessionIdentity& ExpectedSession)
{
	const TWeakObjectPtr<UGGYGOPlayerInput> OriginalProducer(this);
	if (!IsCurrentSession(ExpectedSession) || !FactReceiver.IsBound() || !ReceiverBinding.Consumer.IsValid())
	{
		EndMovementInputSession(ExpectedSession, TEXT("ReceiverUnavailable"));
		return false;
	}
	if (Kind == EGGYGOMovementInputFactKind::RequestStarted
		|| (Kind == EGGYGOMovementInputFactKind::SessionOpened
			&& CurrentSessionMode != EGGYGOMovementInputSessionMode::Cold
			&& CurrentSessionMode != EGGYGOMovementInputSessionMode::Rearm))
	{
		EndMovementInputSession(ExpectedSession, TEXT("ExplicitFactPreparationRequired"));
		return false;
	}
	if (Kind == EGGYGOMovementInputFactKind::SourceUnresolved)
	{
		RetireOriginalQualification(Reason);
		UGGYGOPlayerInput* Producer = OriginalProducer.Get();
		if (!Producer || !Producer->IsCurrentSession(ExpectedSession))
		{
			return false;
		}
	}
	FGGYGOMovementInputFact Fact;
	Fact.Request.Session = ExpectedSession;
	Fact.Request.RequestSerial = RequestSerial;
	Fact.Kind = Kind;
	Fact.Reason = Reason;
	Fact.SessionMode = Kind == EGGYGOMovementInputFactKind::SessionOpened
		? CurrentSessionMode : EGGYGOMovementInputSessionMode::Invalid;
	Fact.StartProof = EGGYGOMovementInputStartProof::Invalid;
	if (!AllocateSerial(LastEventSerial, Fact.EventSerial))
	{
		EndMovementInputSession(ExpectedSession, TEXT("SerialExhausted"));
		return false;
	}
	if (Kind == EGGYGOMovementInputFactKind::SourceUnresolved)
	{
		ReportOnce(Reason, TEXT("Physical source cannot identify a movement request; requires an observed neutral then a real press.")
			+ DescribeSourceProof());
	}
	FPendingFact& Pending = PendingFacts.AddDefaulted_GetRef();
	Pending.Binding = ReceiverBinding;
	Pending.Receiver = FactReceiver;
	Pending.Fact = Fact;
	DeliverPendingFacts();
	UGGYGOPlayerInput* Producer = OriginalProducer.Get();
	return Producer && !Producer->bEndingInput && Producer->IsCurrentSession(ExpectedSession);
}

void UGGYGOPlayerInput::DeliverPendingFacts()
{
	if (bEndingInput)
	{
		// Destruction can invalidate weak self before End publishes its terminal fact.
		// Move all issued copies out before callouts; never touch producer fields afterward.
		TArray<FPendingFact> TerminalFacts = MoveTemp(PendingFacts);
		for (const FPendingFact& Pending : TerminalFacts)
		{
			if (Pending.Receiver.IsBound() && Pending.Binding.Consumer.IsValid())
			{
				Pending.Receiver.Execute(Pending.Binding, Pending.Fact);
			}
		}
		return;
	}
	if (bDeliveringFacts || bBatchingFacts)
	{
		return;
	}
	const TWeakObjectPtr<UGGYGOPlayerInput> OriginalProducer(this);
	bDeliveringFacts = true;
	while (UGGYGOPlayerInput* Producer = OriginalProducer.Get())
	{
		if (Producer->bEndingInput)
		{
			return;
		}
		if (Producer->PendingFacts.IsEmpty())
		{
			Producer->bDeliveringFacts = false;
			return;
		}
		// Remove before calling out; reentry appends after all previously issued facts.
		FPendingFact Pending = MoveTemp(Producer->PendingFacts[0]);
		Producer->PendingFacts.RemoveAt(0);
		if (Pending.Receiver.IsBound() && Pending.Binding.Consumer.IsValid())
		{
			Pending.Receiver.Execute(Pending.Binding, Pending.Fact);
		}
		else if (Producer->IsCurrentSession(Pending.Fact.Request.Session))
		{
			Producer->ReportOnce(TEXT("ReceiverUnavailable"), TEXT("Original receiver/consumer expired before synchronous fact delivery."));
			if (UGGYGOPlayerInput* CurrentProducer = OriginalProducer.Get())
			{
				CurrentProducer->EndMovementInputSession(Pending.Fact.Request.Session, TEXT("ReceiverUnavailable"));
			}
		}
	}
}

void UGGYGOPlayerInput::EndMovementInputSession(const FGGYGOMovementInputSessionIdentity& Session, FName Reason)
{
	if (!IsCurrentSession(Session))
	{
		return;
	}
	RetiringMovementInputEvaluationSessionSerial = Session.SessionSerial;
	InvalidatePendingMovementInputEvaluation(TEXT("原输入 Session 已退役。"));
	FMovementInputEvaluationEvent OriginalEvaluationObservers = MoveTemp(MovementInputEvaluationObservers);
	MovementInputEvaluationObservers.Clear();
	const FString EvaluationEndReason = MakeError(TEXT("原输入 Session 已退役：") + Reason.ToString());
	ON_SCOPE_EXIT
	{
		OriginalEvaluationObservers.Broadcast(EGGYGOMovementInputEvaluationState::Invalidated, EvaluationEndReason);
	};
	const FGGYGOMovementInputConsumerBindingId OriginalBinding = ReceiverBinding;
	const FGGYGOMovementInputFactDelegate OriginalReceiver = FactReceiver;
	const TWeakObjectPtr<UGGYGOPlayerInput> OriginalProducer(this);
	const bool bEndingAtEntry = bEndingInput;
	RetireOriginalQualification(Reason.IsNone() ? FName(TEXT("ExplicitSessionEnd")) : Reason);
	if (!bEndingAtEntry)
	{
		UGGYGOPlayerInput* Producer = OriginalProducer.Get();
		if (!Producer || !Producer->IsCurrentSession(Session))
		{
			return;
		}
	}
	else if (!IsCurrentSession(Session))
	{
		return;
	}
	if (!bInsideFlush)
	{
		EstablishMovementReleaseBarrier(Reason.IsNone() ? FName(TEXT("ExplicitSessionEnd")) : Reason,
			/*bPreserveProvenNeutral=*/true);
	}
	FGGYGOMovementInputFact Fact;
	Fact.Request.Session = Session;
	Fact.Request.RequestSerial = ActiveRequestSerial;
	Fact.Kind = EGGYGOMovementInputFactKind::SessionInvalidated;
	Fact.Reason = Reason.IsNone() ? FName(TEXT("ExplicitSessionEnd")) : Reason;
	const bool bHasEvent = AllocateSerial(LastEventSerial, Fact.EventSerial);
	// Detach before calling out. Reentrant End(old) cannot remove a successor.
	FactReceiver.Unbind();
	ReceiverBinding = {};
	CurrentSession = {};
	CurrentSessionMode = EGGYGOMovementInputSessionMode::Invalid;
	if (RouteObserver)
	{
		RouteObserver->Detach();
		RouteObserver = nullptr;
	}
	SessionPawn.Reset();
	SessionComponent.Reset();
	SessionAction.Reset();
	SessionSubsystem.Reset();
	RouteMappings.Reset();
	ActiveRequestSerial = 0;
	bNeutralConfirmed = false;
	bRequestSourceUnresolved = false;
	if (bHasEvent && OriginalReceiver.IsBound())
	{
		FPendingFact& Pending = PendingFacts.AddDefaulted_GetRef();
		Pending.Binding = OriginalBinding;
		Pending.Receiver = OriginalReceiver;
		Pending.Fact = Fact;
		DeliverPendingFacts();
	}
}

EGGYGOMovementInputRequestQueryResult UGGYGOPlayerInput::QueryMovementInputRequest(
	const FGGYGOMovementInputSessionIdentity& OriginalSession,
	FGGYGOMovementInputRequestIdentity& OutRequest, FString& OutError) const
{
	using EResult = EGGYGOMovementInputRequestQueryResult;
	OutRequest = {};
	OutError.Reset();
	if (!IsCurrentSession(OriginalSession))
	{
		OutError = MakeError(TEXT("Request lookup refers to a stale or foreign source session."));
		return EResult::Unavailable;
	}
	if (!ValidateCurrentRoute(OutError))
	{
		return EResult::Unavailable;
	}
	const bool bHasOriginalReceiver = FactReceiver.IsBound() && ReceiverBinding.Consumer.IsValid();
	const ESourceProof Proof = bHasOriginalReceiver ? ReadSourceProof() : ESourceProof::Unknown;
	if (!bHasOriginalReceiver || ActiveRequestSerial == 0 || bRequestSourceUnresolved || Proof != ESourceProof::Held)
	{
		if (bHasOriginalReceiver && ActiveRequestSerial == 0 && !bRequestSourceUnresolved && Proof == ESourceProof::Neutral)
		{
			return EResult::NotHeld;
		}
		OutError = MakeError(TEXT("No attached, proven physical movement request is held in this session.") + DescribeSourceProof());
		// Unknown includes the ordinary first observation wait. Held without an allocated request
		// also requires original release/press proof; neither condition is real Neutral.
		return bHasOriginalReceiver ? EResult::AwaitingPhysicalProof : EResult::Unavailable;
	}
	OutRequest.Session = OriginalSession;
	OutRequest.RequestSerial = ActiveRequestSerial;
	return EResult::Held;
}

EGGYGOMovementInputRequestQueryResult UGGYGOPlayerInput::QueryMovementInputActionValue(
	const FGGYGOMovementInputRequestIdentity& OriginalRequest,
	FVector2D& OutActionValue, FString& OutError) const
{
	using EResult = EGGYGOMovementInputRequestQueryResult;
	OutActionValue = FVector2D::ZeroVector;
	OutError.Reset();
	if (!IsInGameThread() || OriginalRequest.RequestSerial == 0)
	{
		OutError = MakeError(TEXT("Action 查询需要 GameThread 上原 Source 已发行的非零请求。"));
		return EResult::Unavailable;
	}
	FGGYGOMovementInputRequestIdentity CurrentRequest;
	const EResult Result = QueryMovementInputRequest(OriginalRequest.Session, CurrentRequest, OutError);
	if (Result != EResult::Held) { return Result; }
	if (CurrentRequest != OriginalRequest)
	{
		OutError = MakeError(TEXT("Action 查询的原请求已被后继请求替换。"));
		return EResult::Unavailable;
	}
	if (!HasCurrentCompletedMovementInputEvaluation(OutError)) { return EResult::AwaitingPhysicalProof; }
	return ReadEvaluatedMovementInputActionValue(OutActionValue, OutError);
}

bool UGGYGOPlayerInput::HasCurrentCompletedMovementInputEvaluation(FString& OutError) const
{
	if (bEvaluatingMovementAction || !MovementActionEvaluation.IsSet() || !MovementActionEvaluation->bCompleted
		|| MovementActionEvaluation->Session != CurrentSession
		|| RetiringMovementInputEvaluationSessionSerial == CurrentSession.SessionSerial
		|| MovementActionEvaluation->FrameNumber != GFrameCounter
		|| MovementActionEvaluation->ObservationRevision != ObservationRevision)
	{
		OutError = MakeError(TEXT("原 Session 的 Action 本帧尚未完整评价，或处理后输入已变化；等待原生评价。"));
		return false;
	}
	return true;
}

EGGYGOMovementInputRequestQueryResult UGGYGOPlayerInput::ReadEvaluatedMovementInputActionValue(
	FVector2D& OutActionValue, FString& OutError) const
{
	using EResult = EGGYGOMovementInputRequestQueryResult;
	OutActionValue = FVector2D::ZeroVector;
	const UInputAction* Action = SessionAction.Get(); // 原 Query 已核验该 Action 及其 Axis2D 路由。
	const FInputActionInstance* Instance = FindActionInstanceData(Action);
	if (!Instance)
	{
		OutError = MakeError(TEXT("原 Session 的 ActionInstance 尚未可读。"));
		return EResult::AwaitingPhysicalProof;
	}
	const FInputActionValue Value = Instance->GetValue();
	if (Instance->GetSourceAction().Get() != Action || Value.GetValueType() != EInputActionValueType::Axis2D)
	{
		OutError = MakeError(TEXT("原 ActionInstance 的来源或 Axis2D 类型不匹配。"));
		return EResult::Unavailable;
	}
	const FVector2D Axis = Value.Get<FVector2D>();
	if (!FMath::IsFinite(Axis.X) || !FMath::IsFinite(Axis.Y))
	{
		OutError = MakeError(TEXT("原 ActionInstance 的 Axis2D 含非有限值。"));
		return EResult::Unavailable;
	}
	OutActionValue = Axis;
	return EResult::Held;
}

void UGGYGOPlayerInput::InvalidatePendingMovementInputEvaluation(const TCHAR* Reason)
{
	if (ActiveMovementInputEvaluationProof.IsValid()
		&& ActiveMovementInputEvaluationProof->State == EGGYGOMovementInputEvaluationState::Waiting)
	{
		ActiveMovementInputEvaluationProof->State = EGGYGOMovementInputEvaluationState::Invalidated;
		ActiveMovementInputEvaluationProof->FailureReason = MakeError(Reason);
	}
	ActiveMovementInputEvaluationProof.Reset();
	MovementActionEvaluation.Reset();
}

bool UGGYGOPlayerInput::CaptureMovementInputEvaluationToken(const FGGYGOMovementInputSessionIdentity& OriginalSession,
	FGGYGOMovementInputEvaluationToken& OutToken, FString& OutError)
{
	OutError.Reset();
	if (!IsInGameThread() || OutToken.IsSet() || !IsCurrentSession(OriginalSession)
		|| RetiringMovementInputEvaluationSessionSerial == OriginalSession.SessionSerial
		|| !bEvaluatingMovementAction || bMovementActionEvaluationInterrupted || !MovementActionEvaluation.IsSet()
		|| MovementActionEvaluation->Session != OriginalSession || MovementActionEvaluation->EvaluationSerial == 0
		|| MovementActionEvaluation->FrameNumber != GFrameCounter
		|| MovementActionEvaluation->ObservationRevision != ObservationRevision)
	{
		OutError = MakeError(TEXT("只能把原 Session 在途自然评价捕获到空 Token；不采用完成后的 latest 评价。"));
		return false;
	}
	if (!ValidateCurrentRoute(OutError)) { return false; }
	if (!ActiveMovementInputEvaluationProof.IsValid())
	{
		ActiveMovementInputEvaluationProof = MakeShared<FGGYGOMovementInputEvaluationProof>();
		ActiveMovementInputEvaluationProof->Session = OriginalSession;
		ActiveMovementInputEvaluationProof->EvaluationSerial = MovementActionEvaluation->EvaluationSerial;
	}
	OutToken.Proof = ActiveMovementInputEvaluationProof;
	return true;
}

EGGYGOMovementInputEvaluationState UGGYGOPlayerInput::ValidateMovementInputEvaluationToken(
	const FGGYGOMovementInputEvaluationToken& OriginalToken, UGGYGOPlayerInput*& OutProducer, FString& OutError)
{
	using EState = EGGYGOMovementInputEvaluationState;
	OutProducer = nullptr;
	OutError.Reset();
	if (!IsInGameThread() || !OriginalToken.Proof.IsValid())
	{
		OutError = TEXT("[Input.Evaluation] 原 edge 没有可查询的评价 Proof，或查询不在 GameThread。");
		return EState::Invalidated;
	}
	const auto& Proof = OriginalToken.Proof;
	if (Proof->State == EState::Invalidated)
	{
		OutError = Proof->FailureReason;
		return EState::Invalidated;
	}
	UGGYGOPlayerInput* Producer = Cast<UGGYGOPlayerInput>(Proof->Session.Producer.Get());
	if (!Producer || !Producer->IsCurrentSession(Proof->Session)
		|| Producer->RetiringMovementInputEvaluationSessionSerial == Proof->Session.SessionSerial)
	{
		OutError = TEXT("[Input.Evaluation] 原 Producer/Session 已退役，不能借用后继来源。");
		return EState::Invalidated;
	}
	if (!Producer->ValidateCurrentRoute(OutError)) { return EState::Invalidated; }
	if (Proof->State == EState::Waiting
		&& (!Producer->bEvaluatingMovementAction || Producer->bMovementActionEvaluationInterrupted
			|| Producer->ActiveMovementInputEvaluationProof != Proof || !Producer->MovementActionEvaluation.IsSet()
			|| Producer->MovementActionEvaluation->EvaluationSerial != Proof->EvaluationSerial))
	{
		OutError = Producer->MakeError(TEXT("原 edge 的评价在完整返回前已被中断。"));
		return EState::Invalidated;
	}
	OutProducer = Producer;
	return Proof->State;
}

EGGYGOMovementInputEvaluationState UGGYGOPlayerInput::QueryMovementInputEvaluationToken(
	const FGGYGOMovementInputEvaluationToken& OriginalToken, FString& OutError)
{
	UGGYGOPlayerInput* Producer = nullptr;
	return ValidateMovementInputEvaluationToken(OriginalToken, Producer, OutError);
}

EGGYGOMovementInputEvaluationState UGGYGOPlayerInput::QueryStepStartInputFact(
	const FGGYGOMovementInputEvaluationToken& OriginalEdgeToken, FGGYGOMovementInputStepFact& OutFact, FString& OutError)
{
	using EState = EGGYGOMovementInputEvaluationState;
	OutFact = {};
	UGGYGOPlayerInput* Producer = nullptr;
	EGGYGOMovementInputRequestQueryResult InputState;
	const EState Readiness = ValidateStepStartInputReadiness(OriginalEdgeToken, Producer, InputState, OutError);
	if (Readiness != EState::Completed) { return Readiness; }
	FVector2D Axis = FVector2D::ZeroVector;
	if (InputState == EGGYGOMovementInputRequestQueryResult::Held)
	{
		const auto ValueResult = Producer->ReadEvaluatedMovementInputActionValue(Axis, OutError);
		if (ValueResult == EGGYGOMovementInputRequestQueryResult::AwaitingPhysicalProof) { return EState::Waiting; }
		if (ValueResult != EGGYGOMovementInputRequestQueryResult::Held) { return EState::Invalidated; }
	}
	// 原路由已核原 PC；Yaw 在真正准入查询时读取，不属于 edge 完成快照。
	const float ControlYaw = Producer->GetOuterAPlayerController()->GetControlRotation().Yaw;
	if (!FMath::IsFinite(ControlYaw))
	{
		OutError = Producer->MakeError(TEXT("真正段首的原 Controller Yaw 含非有限值。"));
		return EState::Invalidated;
	}
	OutFact.SourceSessionSerial = OriginalEdgeToken.Proof->Session.SessionSerial;
	OutFact.OriginalEdgeEvaluationSerial = OriginalEdgeToken.Proof->EvaluationSerial;
	OutFact.StepEvaluationSerial = Producer->MovementActionEvaluation->EvaluationSerial;
	OutFact.InputState = InputState;
	OutFact.ActionValue = Axis;
	OutFact.ControlYaw = ControlYaw;
	return EState::Completed;
}

EGGYGOMovementInputEvaluationState UGGYGOPlayerInput::ValidateStepStartInputReadiness(
	const FGGYGOMovementInputEvaluationToken& OriginalEdgeToken, UGGYGOPlayerInput*& OutProducer,
	EGGYGOMovementInputRequestQueryResult& OutInputState, FString& OutError)
{
	using EState = EGGYGOMovementInputEvaluationState;
	OutInputState = EGGYGOMovementInputRequestQueryResult::Unavailable;
	const EState EdgeState = ValidateMovementInputEvaluationToken(OriginalEdgeToken, OutProducer, OutError);
	if (EdgeState != EState::Completed) { return EdgeState; }
	if (!OutProducer->HasCurrentCompletedMovementInputEvaluation(OutError)) { return EState::Waiting; }
	FGGYGOMovementInputRequestIdentity CurrentRequest;
	const auto InputState = OutProducer->QueryMovementInputRequest(OriginalEdgeToken.Proof->Session, CurrentRequest, OutError);
	// 移动来源尚无物理证明（如聚焦／出生后未碰移动键）时段首不等待：事实记为 AwaitingPhysicalProof、零轴，
	// 消费者按当前朝向起段。只用于段首方向；移动执行仍只接受 QueryMovementInputRequest 的 Held。
	if (InputState != EGGYGOMovementInputRequestQueryResult::Held
		&& InputState != EGGYGOMovementInputRequestQueryResult::NotHeld
		&& InputState != EGGYGOMovementInputRequestQueryResult::AwaitingPhysicalProof) { return EState::Invalidated; }
	if (InputState == EGGYGOMovementInputRequestQueryResult::AwaitingPhysicalProof) { OutError.Reset(); }
	if (InputState == EGGYGOMovementInputRequestQueryResult::Held)
	{
		const auto* Instance = OutProducer->FindActionInstanceData(OutProducer->SessionAction.Get());
		if (!Instance)
		{
			OutError = OutProducer->MakeError(TEXT("原 Session 的 ActionInstance 尚未可读。"));
			return EState::Waiting;
		}
		if (Instance->GetSourceAction().Get() != OutProducer->SessionAction.Get())
		{
			OutError = OutProducer->MakeError(TEXT("原 ActionInstance 来源不匹配。"));
			return EState::Invalidated;
		}
	}
	OutInputState = InputState;
	return EState::Completed;
}

EGGYGOMovementInputEvaluationState UGGYGOPlayerInput::QueryStepStartInputReadiness(
	const FGGYGOMovementInputEvaluationToken& OriginalEdgeToken, FString& OutError)
{
	UGGYGOPlayerInput* Producer = nullptr;
	EGGYGOMovementInputRequestQueryResult InputState;
	return ValidateStepStartInputReadiness(OriginalEdgeToken, Producer, InputState, OutError);
}

bool UGGYGOPlayerInput::ValidateStepStartInputFact(const FGGYGOMovementInputEvaluationToken& OriginalEdgeToken,
	const FGGYGOMovementInputStepFact& Fact, FString& OutError)
{
	UGGYGOPlayerInput* Producer = nullptr;
	EGGYGOMovementInputRequestQueryResult InputState;
	if (ValidateStepStartInputReadiness(OriginalEdgeToken, Producer, InputState, OutError)
		!= EGGYGOMovementInputEvaluationState::Completed)
	{
		return false;
	}
	if (Fact.SourceSessionSerial != OriginalEdgeToken.Proof->Session.SessionSerial
		|| Fact.OriginalEdgeEvaluationSerial != OriginalEdgeToken.Proof->EvaluationSerial
		|| Fact.StepEvaluationSerial != Producer->MovementActionEvaluation->EvaluationSerial || Fact.InputState != InputState)
	{
		OutError = Producer->MakeError(TEXT("已取段首事实的原来源、评价或输入状态已变化。"));
		return false;
	}
	FVector2D Axis = FVector2D::ZeroVector;
	if (InputState == EGGYGOMovementInputRequestQueryResult::Held
		&& Producer->ReadEvaluatedMovementInputActionValue(Axis, OutError) != EGGYGOMovementInputRequestQueryResult::Held)
	{
		return false;
	}
	const float ControlYaw = Producer->GetOuterAPlayerController()->GetControlRotation().Yaw;
	if (!FMath::IsFinite(ControlYaw) || Fact.ActionValue != Axis || Fact.ControlYaw != ControlYaw)
	{
		OutError = TEXT("[Input.Evaluation] 已取段首事实的原评价/值/Yaw 已变化；不重采替换该请求。");
		return false;
	}
	return true;
}

bool UGGYGOPlayerInput::SubscribeMovementInputEvaluation(const FGGYGOMovementInputEvaluationToken& OriginalToken,
	FGGYGOMovementInputEvaluationDelegate Observer, FDelegateHandle& OutHandle, FString& OutError)
{
	UGGYGOPlayerInput* Producer = nullptr;
	if (ValidateMovementInputEvaluationToken(OriginalToken, Producer, OutError)
		== EGGYGOMovementInputEvaluationState::Invalidated) { return false; }
	if (OutHandle.IsValid() || !Observer.IsBound())
	{
		OutError = Producer->MakeError(TEXT("评价订阅需要空 handle 和有效原回调。"));
		return false;
	}
	const FGGYGOMovementInputEvaluationDelegate OriginalObserver = Observer;
	// 同 Session 可同时有旧 Completed edge 和当前 Pending edge；通知分别核各自 Proof。
	OutHandle = Producer->MovementInputEvaluationObservers.Add(
		FGGYGOMovementInputEvaluationDelegate::CreateLambda(
			[OriginalToken, Observer = MoveTemp(Observer)](EGGYGOMovementInputEvaluationState State, const FString& Diagnostic)
			{
				FString ProofError;
				if (QueryMovementInputEvaluationToken(OriginalToken, ProofError)
					== EGGYGOMovementInputEvaluationState::Invalidated)
				{
					Observer.ExecuteIfBound(EGGYGOMovementInputEvaluationState::Invalidated, ProofError);
					return;
				}
				Observer.ExecuteIfBound(State, Diagnostic);
			}));
	FString ReplayError;
	const auto State = QueryStepStartInputReadiness(OriginalToken, ReplayError);
	if (State != EGGYGOMovementInputEvaluationState::Waiting)
	{
		// 回放可能退订/销毁原资源；此后不再写调用方输出或访问 Producer。
		OriginalObserver.ExecuteIfBound(State, ReplayError);
	}
	return true;
}

void UGGYGOPlayerInput::UnsubscribeMovementInputEvaluation(const FGGYGOMovementInputEvaluationToken& OriginalToken,
	FDelegateHandle& Handle)
{
	const FDelegateHandle OriginalHandle = Handle;
	Handle.Reset();
	if (!IsInGameThread() || !OriginalHandle.IsValid() || !OriginalToken.Proof.IsValid()) { return; }
	UGGYGOPlayerInput* Producer = Cast<UGGYGOPlayerInput>(OriginalToken.Proof->Session.Producer.Get());
	if (Producer && Producer->IsCurrentSession(OriginalToken.Proof->Session))
	{
		Producer->MovementInputEvaluationObservers.Remove(OriginalHandle);
	}
}

const UGGYGOLocalPlayer* UGGYGOPlayerInput::FindKeyBindingMenuLocalPlayer(const UEnhancedInputUserSettings& Settings) const
{
	const APlayerController* Controller = GetOuterAPlayerController();
	const UGGYGOLocalPlayer* LocalPlayer = IsValid(Controller) ? Cast<UGGYGOLocalPlayer>(Controller->GetLocalPlayer()) : nullptr;
	if (bEndingInput || !IsValid(LocalPlayer) || LocalPlayer->IsInputMappingRemovalStarted() || Settings.GetLocalPlayer() != LocalPlayer
		|| Controller->IsActorBeingDestroyed() || Controller->PlayerInput != this)
	{
		return nullptr;
	}
	const UEnhancedInputLocalPlayerSubsystem* Subsystem = LocalPlayer->GetSubsystem<UEnhancedInputLocalPlayerSubsystem>();
	return Subsystem && Subsystem->GetUserSettings() == &Settings && Subsystem->GetPlayerInput() == this ? LocalPlayer : nullptr;
}

void UGGYGOPlayerInput::BeginKeyBindingMenuObservation(const UEnhancedInputUserSettings& Settings, const TSharedRef<SWidget>& Menu)
{
	if (!FSlateApplication::IsInitialized() || bInsideFlush) { return; }
	if (KeyBindingMenuObservation)
	{
		if (KeyBindingMenuObservation->TransferClosingMenu(Settings, Menu)) { return; }
		KeyBindingMenuObservation->Finish(TEXT("KeyBindingMenuFocusGap"));
	}
	const UGGYGOLocalPlayer* LocalPlayer = FindKeyBindingMenuLocalPlayer(Settings);
	const UGameViewportClient* ViewportClient = LocalPlayer ? LocalPlayer->ViewportClient.Get() : nullptr;
	const TSharedPtr<SViewport> Viewport = ViewportClient ? ViewportClient->GetGameViewportWidget() : nullptr;
	if (!Viewport) { return; }
	FSlateApplication& Slate = FSlateApplication::Get();
	const int32 KeyboardUserIndex = Slate.GetUserIndexForKeyboard();
	const TSharedPtr<FSlateUser> KeyboardUser = Slate.GetUser(KeyboardUserIndex);
	const FPlatformUserId PlatformUser = LocalPlayer->GetPlatformUserId();
	// 与 Slate 原生键盘入口的 FKeyEvent(UserIndex) 使用相同的设备身份，逐事件核验。
	const FInputDeviceId KeyboardDevice = FInputDeviceId::CreateFromInternalId(KeyboardUserIndex);
	const TSharedPtr<SWindow> Window = Slate.FindWidgetWindow(Viewport.ToSharedRef());
	if (!KeyboardUser || KeyboardUser->GetPlatformUserId() != PlatformUser || !IsConnectedInputDeviceForUser(KeyboardDevice, PlatformUser)
		|| KeyboardUser->GetFocusedWidget() != Viewport || !IsActiveKeyBindingWindow(Slate, Window))
	{
		return;
	}
	const TSharedRef<FKeyBindingMenuObservation> Observation = MakeShared<FKeyBindingMenuObservation>(
		*this, Settings, Menu, Viewport.ToSharedRef(), Window.ToSharedRef(), KeyboardUserIndex, PlatformUser, KeyboardDevice);
	if (Observation->Start())
	{
		KeyBindingMenuObservation = Observation;
	}
}

void UGGYGOPlayerInput::BeginKeyBindingMenuClose(const UEnhancedInputUserSettings& Settings, const SWidget& Menu)
{
	if (KeyBindingMenuObservation)
	{
		KeyBindingMenuObservation->BeginClose(Menu);
	}
	const UGGYGOLocalPlayer* LocalPlayer = FindKeyBindingMenuLocalPlayer(Settings);
	if (LocalPlayer && CurrentSession.SessionSerial == 0)
	{
		// 无改键也可能因视口 Flush 退役。由真实重建通知现有装配链，仍使用默认的按住需松开选项。
		LocalPlayer->GetSubsystem<UEnhancedInputLocalPlayerSubsystem>()->RequestRebuildControlMappings();
	}
}

void UGGYGOPlayerInput::ObserveKeyBindingMenuKey(const FKeyEvent& KeyEvent, EInputEvent Event)
{
	if (bInsideFlush) { return; }
	InvalidatePendingMovementInputEvaluation(TEXT("改键界面收到实际按键事件，原评价不再连续。"));
	if (bEvaluatingMovementAction) { bMovementActionEvaluationInterrupted = true; }
	const ESourceProof Before = ReadSourceProof();
	const bool bHadParticipants = HasParticipatingMovementSources();
	const FNativePhysicalObservation Native = ObservePhysicalInput(FInputKeyEventArgs(
		nullptr, KeyEvent.GetInputDeviceId(), KeyEvent.GetKey(), Event, 1.0f, false, KeyEvent.GetEventTimestamp()));
	if (Event != IE_Released)
	{
		for (const FNativePhysicalSourceObservation& Source : Native.Sources)
		{
			FMovementSourceObligation& Obligation = FindOrAddMovementSourceObligation(*FindPhysicalSource(Source.Key, Source.Device));
			Obligation.ReleaseAfterObservationRevision = Native.Revision;
			Obligation.ReleaseReason = TEXT("HeldInKeyBindingMenu");
		}
	}
	// 菜单观察只更新物理事实，不派发玩法键或移动请求。
	ProjectMovementObservation(Native, Before, bHadParticipants);
}

void UGGYGOPlayerInput::ObserveKeyBindingMenuRelease(const UEnhancedInputUserSettings& Settings, const FKeyEvent& KeyUp)
{
	const FKey Key = KeyUp.GetKey().GetVirtualKey();
	const FInputDeviceId Device = KeyUp.GetInputDeviceId();
	const UGGYGOLocalPlayer* LocalPlayer = FindKeyBindingMenuLocalPlayer(Settings);
	if (bInsideFlush || KeyUp.IsRepeat() || !Key.IsValid() || !Key.IsDigital()
		|| !LocalPlayer || !IsConnectedInputDeviceForUser(Device, LocalPlayer->GetPlatformUserId()))
	{
		return;
	}
	const FPhysicalSource* Source = FindPhysicalSource(Key, Device);
	if (!Source || ReadPhysicalSourceProof(*Source) != ESourceProof::Neutral)
	{
		ObserveKeyBindingMenuKey(KeyUp, IE_Released);
	}
	UE_LOG(LogGGYGOMovementInput, Verbose,
		TEXT("[Input.PhysicalObservation] PlayerInput=%s Key=%s Device=%d Revision=%llu Reason=SlateBindingKeyUp"),
		*GetPathName(), *Key.ToString(), Device.GetId(), static_cast<unsigned long long>(ObservationRevision));
}

UGGYGOPlayerInput::FNativePhysicalObservation UGGYGOPlayerInput::ObservePhysicalInput(const FInputKeyEventArgs& Params)
{
	FNativePhysicalObservation Observation;
	if (Params.IsSimulatedInput() || bInsideFlush || !Params.Key.IsValid())
	{
		return Observation;
	}
	uint64 Revision = 0;
	if (!AllocateSerial(ObservationRevision, Revision))
	{
		return Observation;
	}
	Observation.Revision = Revision;
	auto AddSourceObservation = [&Observation, &Params](const FKey& Key) -> FNativePhysicalSourceObservation&
	{
		FNativePhysicalSourceObservation& Added = Observation.Sources.AddDefaulted_GetRef();
		Added.Key = Key;
		Added.Device = Params.InputDevice;
		return Added;
	};
	const FKey Key = Params.Key.GetVirtualKey();
	if (Key.IsDigital())
	{
		FPhysicalSource& Source = FindOrAddPhysicalSource(Key, Params.InputDevice);
		FNativePhysicalSourceObservation& SourceObservation = AddSourceObservation(Key);
		if (!Params.InputDevice.IsValid())
		{
			Source.bUnproven = true;
			Source.NativeProofGapRevision = Revision;
			Source.UnprovenReason = TEXT("InputDeviceUnresolved");
			return Observation;
		}
		// Native edge proof does not depend on a movement route or recovery obligation.
		const bool bCanRecordPressEdge = !Source.bDigitalDown && !Source.bUnproven && !Source.HasNativeReleaseGap();
		switch (Params.Event)
		{
		case IE_Pressed:
			SourceObservation.bRealHeldEdge = bCanRecordPressEdge;
			SourceObservation.bRealDigitalPress = bCanRecordPressEdge;
			Source.bDigitalDown = true;
			break;
		case IE_DoubleClick:
			Source.bDigitalDown = true;
			break;
		case IE_Released:
			RecordDigitalRelease(Source, Revision);
			SourceObservation.bRealRelease = true;
			break;
		case IE_Repeat:
			if (!Source.bDigitalDown)
			{
				Source.UnprovenReason = TEXT("MissingPhysicalPress");
				Source.NativeProofGapRevision = Revision;
			}
			Source.bUnproven |= !Source.bDigitalDown;
			Source.bDigitalDown = true;
			break;
		default:
			Source.bUnproven = true;
			Source.NativeProofGapRevision = Revision;
			Source.UnprovenReason = TEXT("UnsupportedKeyEvent");
			break;
		}
		return Observation;
	}
	auto ObserveAxis = [this, &AddSourceObservation, &Params, Revision](const FKey& AxisKey, uint8 Mask, int32 Component)
	{
		FPhysicalSource& Source = FindOrAddPhysicalSource(AxisKey, Params.InputDevice);
		FNativePhysicalSourceObservation& SourceObservation = AddSourceObservation(AxisKey);
		if (!Params.InputDevice.IsValid() || Params.NumSamples != 1 || !FMath::IsFinite(Params.AmountDepressed)
			|| Mask == 0 || Component == INDEX_NONE)
		{
			Source.bUnproven = true;
			Source.NativeProofGapRevision = Revision;
			Source.ObservedAxes = 0;
			for (uint64& AxisRevision : Source.AxisObservationRevisions)
			{
				AxisRevision = 0;
			}
			Source.UnprovenReason = !Params.InputDevice.IsValid() ? FName(TEXT("InputDeviceUnresolved"))
				: Params.NumSamples != 1 ? FName(TEXT("MergedOrMissingAxisSamples"))
				: !FMath::IsFinite(Params.AmountDepressed) ? FName(TEXT("NonFiniteAxisSample"))
				: FName(TEXT("IncompleteVectorEvent"));
			return;
		}
		const bool bWasProvenNeutral = !Source.bUnproven && !Source.HasNativeReleaseGap()
			&& Source.ObservedAxes == RequiredAxes(AxisKey) && Source.RawValue.SizeSquared() == 0;
		Source.RawValue[Component] = Params.AmountDepressed;
		Source.AxisObservationRevisions[Component] = Revision;
		Source.ObservedAxes |= Mask;
		Source.bUnproven = Source.ObservedAxes != RequiredAxes(AxisKey);
		if (Source.bUnproven)
		{
			Source.NativeProofGapRevision = Revision;
			Source.UnprovenReason = TEXT("MissingAxisComponents");
		}
		else if (Source.RawValue.SizeSquared() == 0)
		{
			Source.LastRealReleaseRevision = Revision;
			Source.LastRealReleaseProofStartRevision = Revision;
			for (int32 Axis = 0; Axis < 3; ++Axis)
			{
				if ((RequiredAxes(AxisKey) & (1 << Axis)) != 0)
				{
					Source.LastRealReleaseProofStartRevision = FMath::Min(Source.LastRealReleaseProofStartRevision, Source.AxisObservationRevisions[Axis]);
				}
			}
			Source.UnprovenReason = NAME_None;
			SourceObservation.bRealRelease = true;
		}
		else if (!Source.HasNativeReleaseGap())
		{
			Source.UnprovenReason = NAME_None;
			SourceObservation.bRealHeldEdge = bWasProvenNeutral;
		}
	};
	// Paired scalar events remain the only supported complete vector observation.
	ObserveAxis(Key, Key.IsAxis1D() || Key.IsButtonAxis() ? 0b001 : 0, Key.IsAxis1D() || Key.IsButtonAxis() ? 0 : INDEX_NONE);
	const FKey Paired = Key.GetPairedAxisKey();
	if (Paired.IsValid())
	{
		const EPairedAxis Axis = Key.GetPairedAxis();
		const int32 Component = Axis == EPairedAxis::X ? 0 : Axis == EPairedAxis::Y ? 1 : Axis == EPairedAxis::Z ? 2 : INDEX_NONE;
		ObserveAxis(Paired, Component != INDEX_NONE ? uint8(1 << Component) : 0, Component);
	}
	return Observation;
}

UGGYGOPlayerInput::FPhysicalObservation UGGYGOPlayerInput::ProjectMovementObservation(
	const FNativePhysicalObservation& Native, ESourceProof Before, bool bHadParticipantsBefore)
{
	FPhysicalObservation Observation;
	Observation.Revision = Native.Revision;
	Observation.Before = Before;
	Observation.bHadParticipantsBefore = bHadParticipantsBefore;
	if (Native.Revision == 0)
	{
		return Observation;
	}
	for (const FNativePhysicalSourceObservation& SourceObservation : Native.Sources)
	{
		const FPhysicalSource* Source = FindPhysicalSource(SourceObservation.Key, SourceObservation.Device);
		check(Source); // The synchronous native observation just installed this exact record.
		const bool bMapped = IsMappedMovementSource(Source->Key);
		FMovementSourceObligation* Obligation = nullptr;
		if (bMapped || FindMovementSourceObligation(*Source))
		{
			Obligation = &FindOrAddMovementSourceObligation(*Source);
			Obligation->bParticipant |= bMapped;
		}
		const bool bRequiresRelease = IsMovementReleaseRequired(*Source);
		if (Obligation && SourceObservation.bRealRelease && !bMapped && !bRequiresRelease)
		{
			Obligation->bParticipant = false;
		}
		Observation.bRealHeldEdge |= bMapped && !bRequiresRelease && SourceObservation.bRealHeldEdge;
		Observation.bRealDigitalPress |= bMapped && !bRequiresRelease && SourceObservation.bRealDigitalPress;
	}
	Observation.After = ReadSourceProof();
	return Observation;
}

void UGGYGOPlayerInput::UpdateRequestFromSource(const FPhysicalObservation& Observation,
	const FGGYGOMovementInputSessionIdentity& ExpectedSession)
{
	if (!IsCurrentSession(ExpectedSession) || ReceiverBinding.ConsumerBindingSerial == 0)
	{
		return;
	}
	if (Observation.Revision == 0)
	{
		if (bSerialExhausted)
		{
			EndMovementInputSession(ExpectedSession, TEXT("SerialExhausted"));
		}
		return;
	}
	if (Observation.Revision != ObservationRevision)
	{
		ReportOnce(TEXT("NativeInputObservationChanged"), TEXT("Native input reentry changed the original physical observation; no later observation is adopted."));
		EndMovementInputSession(ExpectedSession, TEXT("NativeInputObservationChanged"));
		return;
	}
	FString RouteError;
	if (!ValidateCurrentRoute(RouteError))
	{
		ReportOnce(TEXT("RouteInvalidatedAfterNativeInput"), RouteError);
		EndMovementInputSession(ExpectedSession, TEXT("RouteInvalidatedAfterNativeInput"));
		return;
	}
	const ESourceProof Before = Observation.Before;
	const ESourceProof After = Observation.After;
	if (After == ESourceProof::Unknown)
	{
		const uint64 UnresolvedRequest = ActiveRequestSerial;
		const bool bActualGap = HasParticipatingMovementSources();
		const bool bPublish = UnresolvedRequest != 0 ? !bRequestSourceUnresolved
			: Before != After || bNeutralConfirmed || (bSessionInitialClaimPending && bActualGap);
		// Unknown revokes association, but the original request remains open so its
		// last real release can close the same identity at the consumer.
		bRequestSourceUnresolved |= UnresolvedRequest != 0;
		bNeutralConfirmed = false;
		if (bPublish && (bActualGap || UnresolvedRequest != 0))
		{
			Publish(EGGYGOMovementInputFactKind::SourceUnresolved, UnresolvedRequest, TEXT("SourceProofUnavailable"), ExpectedSession);
		}
		return;
	}
	if (After == ESourceProof::Neutral)
	{
		const uint64 ReleasedRequest = ActiveRequestSerial;
		ActiveRequestSerial = 0;
		bRequestSourceUnresolved = false;
		const bool bPublishNeutral = !bNeutralConfirmed;
		bNeutralConfirmed = true;
		{
			// Reserve both physical-release facts before any receiver can reenter with
			// a new press. This buffer has no Tick, timer or deferred frame execution.
			TGuardValue<bool> BatchGuard(bBatchingFacts, true);
			if (ReleasedRequest != 0)
			{
				Publish(EGGYGOMovementInputFactKind::RequestReleased, ReleasedRequest, NAME_None, ExpectedSession);
			}
			if (bPublishNeutral && IsCurrentSession(ExpectedSession))
			{
				Publish(EGGYGOMovementInputFactKind::NeutralConfirmed, 0, NAME_None, ExpectedSession);
			}
		}
		DeliverPendingFacts();
		return;
	}
	const bool bColdPhysicalPress = bSessionInitialClaimPending
		&& CurrentSessionMode == EGGYGOMovementInputSessionMode::Cold && Observation.bRealDigitalPress
		&& (Before == ESourceProof::Neutral || !Observation.bHadParticipantsBefore);
	const bool bReleasedThenPhysicalPress = bNeutralConfirmed && Before == ESourceProof::Neutral && Observation.bRealHeldEdge;
	if (ActiveRequestSerial == 0 && (bColdPhysicalPress || bReleasedThenPhysicalPress))
	{
		CommitPhysicalRequest(bColdPhysicalPress ? EGGYGOMovementInputStartProof::ColdPhysicalPress
			: EGGYGOMovementInputStartProof::ReleasedThenPhysicalPress, ExpectedSession);
	}
	else if (ActiveRequestSerial == 0)
	{
		const bool bPublish = bNeutralConfirmed || Before != After;
		bNeutralConfirmed = false;
		if (bPublish)
		{
			Publish(EGGYGOMovementInputFactKind::SourceUnresolved, 0, TEXT("HeldWithoutProvenPress"), ExpectedSession);
		}
	}
}

bool UGGYGOPlayerInput::InputKey(const FInputKeyEventArgs& Params)
{
	InvalidatePendingMovementInputEvaluation(TEXT("原评价完成前出现新的 InputKey；不把后继输入补到旧 edge。"));
	if (bEvaluatingMovementAction) { bMovementActionEvaluationInterrupted = true; }
	const TWeakObjectPtr<UGGYGOPlayerInput> OriginalProducer(this);
	const FString OriginalProducerPath = GetPathName();
	const FGGYGOMovementInputSessionIdentity OriginalSession = CurrentSession;
	FString Error;
	if (IsCurrentSession(OriginalSession) && !ValidateCurrentRoute(Error))
	{
		ReportOnce(TEXT("RouteInvalidated"), Error);
		EndMovementInputSession(OriginalSession, TEXT("RouteInvalidated"));
	}
	const ESourceProof Before = ReadSourceProof();
	const bool bHadParticipantsBefore = HasParticipatingMovementSources();
	const FNativePhysicalObservation NativeObservation = ObservePhysicalInput(Params);
	const FPhysicalObservation Observation = ProjectMovementObservation(NativeObservation, Before, bHadParticipantsBefore);
	// Native key processing completes before the source receiver can reenter InputKey.
	const bool bResult = Super::InputKey(Params);
	if (UGGYGOPlayerInput* Producer = OriginalProducer.Get())
	{
		if (!Params.IsSimulatedInput() && !Producer->bInsideFlush && !Producer->bEndingInput)
		{
			Producer->UpdateRequestFromSource(Observation, OriginalSession);
		}
	}
	else
	{
		UE_LOG(LogGGYGOMovementInput, Warning, TEXT("[Input.PhysicalObservation] Producer=%s Reason=ProducerLostDuringNativeInput; no source fact is issued."),
			*OriginalProducerPath);
	}
	// Super's return value describes native handling, not source authenticity.
	return bResult;
}

void UGGYGOPlayerInput::FlushPressedKeys()
{
	InvalidatePendingMovementInputEvaluation(TEXT("原输入已 Flush，评价来源不再连续。"));
	const TWeakObjectPtr<UGGYGOPlayerInput> OriginalProducer(this);
	const bool bWasInsideFlush = bInsideFlush;
	const FInputDeviceId ContinuedKeyboard = !bWasInsideFlush && KeyBindingMenuObservation
		? KeyBindingMenuObservation->ConsumeViewportFocusFlush() : INPUTDEVICEID_NONE;
	bInsideFlush = true;
	RetireOriginalQualification(TEXT("InputFlushed"));
	InvalidatePhysicalInputObservations(TEXT("InputFlushedObservationGap"), ContinuedKeyboard);
	EstablishMovementReleaseBarrier(TEXT("InputFlushedObservationGap"), ContinuedKeyboard.IsValid());
	EndMovementInputSession(CurrentSession, TEXT("InputFlushed"));
	if (!OriginalProducer.IsValid())
	{
		return;
	}
	Super::FlushPressedKeys();
	if (UGGYGOPlayerInput* Producer = OriginalProducer.Get())
	{
		if (!Producer->bEndingInput)
		{
			Producer->bInsideFlush = bWasInsideFlush;
		}
	}
}

void UGGYGOPlayerInput::EvaluateInputDelegates(const TArray<UInputComponent*>& InputComponentStack,
	float DeltaTime, bool bGamePaused, const TArray<TPair<FKey, FKeyState*>>& KeysWithEvents)
{
	const TWeakObjectPtr<UGGYGOPlayerInput> OriginalProducer(this);
	const FGGYGOMovementInputSessionIdentity OriginalSession = CurrentSession;
	const uint64 EvaluationFrame = GFrameCounter;
	const uint64 EvaluationObservationRevision = ObservationRevision;
	const bool bWasEvaluating = bEvaluatingMovementAction;
	// 嵌套评价会改写同一 ActionInstance；外层返栈不能把它认证为外层原始结果。
	bMovementActionEvaluationInterrupted = bWasEvaluating;
	bEvaluatingMovementAction = true;
	InvalidatePendingMovementInputEvaluation(TEXT("后继或嵌套原生评价开始，旧在途评价未完成。"));
	uint64 EvaluationSerial = 0;
	bool bCanReserveEvaluation = false;
	FString Error;
	if (IsCurrentSession(OriginalSession))
	{
		if (bGamePaused || !InputComponentStack.Contains(SessionComponent.Get()))
		{
			EndMovementInputSession(OriginalSession, bGamePaused ? FName(TEXT("InputPaused")) : FName(TEXT("InputComponentRemoved")));
		}
		else if (!ValidateCurrentRoute(Error))
		{
			ReportOnce(TEXT("RouteInvalidated"), Error);
			EndMovementInputSession(OriginalSession, TEXT("RouteInvalidated"));
		}
		else
		{
			bCanReserveEvaluation = !bWasEvaluating
				&& RetiringMovementInputEvaluationSessionSerial != OriginalSession.SessionSerial;
		}
	}
	if (bCanReserveEvaluation && AllocateSerial(LastMovementInputEvaluationSerial, EvaluationSerial))
	{
		// 先预留身份，原 Action 回调只捕获这个 Pending token；完成仍由返栈核验提交。
		MovementActionEvaluation = FMovementActionEvaluation{
			OriginalSession, EvaluationFrame, EvaluationObservationRevision, EvaluationSerial, false};
	}
	if (!OriginalProducer.IsValid()) { return; }
	Super::EvaluateInputDelegates(InputComponentStack, DeltaTime, bGamePaused, KeysWithEvents);
	UGGYGOPlayerInput* Producer = OriginalProducer.Get();
	if (!Producer) { return; }
	Producer->bEvaluatingMovementAction = bWasEvaluating;
	if (bWasEvaluating || Producer->bMovementActionEvaluationInterrupted
		|| !Producer->IsCurrentSession(OriginalSession) || GFrameCounter != EvaluationFrame
		|| Producer->ObservationRevision != EvaluationObservationRevision
		|| Producer->RetiringMovementInputEvaluationSessionSerial == OriginalSession.SessionSerial
		|| !Producer->MovementActionEvaluation.IsSet() || EvaluationSerial == 0
		|| Producer->MovementActionEvaluation->EvaluationSerial != EvaluationSerial
		|| !Producer->ValidateCurrentRoute(Error))
	{
		if (Producer->MovementActionEvaluation.IsSet()
			&& Producer->MovementActionEvaluation->EvaluationSerial == EvaluationSerial)
		{
			Producer->InvalidatePendingMovementInputEvaluation(TEXT("原评价返栈身份已变化，不能完成旧 edge。"));
		}
		if (!bWasEvaluating && Producer->IsCurrentSession(OriginalSession)
			&& Producer->RetiringMovementInputEvaluationSessionSerial != OriginalSession.SessionSerial)
		{
			const FString Diagnostic = Error.IsEmpty()
				? Producer->MakeError(TEXT("本轮原评价未完整可用；原 edge 失效或等待后续自然评价。")) : Error;
			const FMovementInputEvaluationEvent Observers = Producer->MovementInputEvaluationObservers;
			Observers.Broadcast(EGGYGOMovementInputEvaluationState::Waiting, Diagnostic);
		}
		return;
	}
	Producer->MovementActionEvaluation->bCompleted = true;
	if (Producer->ActiveMovementInputEvaluationProof.IsValid())
	{
		Producer->ActiveMovementInputEvaluationProof->State = EGGYGOMovementInputEvaluationState::Completed;
		Producer->ActiveMovementInputEvaluationProof.Reset();
	}
	// 完成通知可重入并退役 Source；所有写入先提交，回调只由消费者重新核自己的原段。
	const FMovementInputEvaluationEvent Observers = Producer->MovementInputEvaluationObservers;
	if (UE_LOG_ACTIVE(LogGGYGOMovementInput, Verbose))
	{
		// 这是原评价真正完成后的观察；入口帧与完成帧分别取证，不由 CMC/Finalize 推回。
		const uint64 CompletedFrame = GFrameCounter;
		const APlayerController* Controller = Producer->GetOuterAPlayerController();
		const FString WorldPath = GetPathNameSafe(Controller->GetWorld());
		const FString ControllerPath = GetPathNameSafe(Controller);
		const FString PawnPath = GetPathNameSafe(Producer->SessionPawn.Get());
		const FString ProducerPath = Producer->GetPathName();
		const FString ActionPath = GetPathNameSafe(Producer->SessionAction.Get());
		const uint64 PhysicalRequest = Producer->ActiveRequestSerial;
		FVector2D Axis;
		FString ValueDiagnostic;
		const bool bValueReadable = Producer->ReadEvaluatedMovementInputActionValue(Axis, ValueDiagnostic)
			== EGGYGOMovementInputRequestQueryResult::Held;
		const FString ActionValue = bValueReadable
			? FString::Printf(TEXT("(X=%.17g,Y=%.17g)"), Axis.X, Axis.Y) : FString(TEXT("Unavailable"));
		// 日志 sink 也可外调；从此只用局部纯值及原 observer 快照，不再访问 Producer。
		UE_LOG(LogGGYGOMovementInput, Verbose,
			TEXT("[Input.MovementEvaluation] Phase=Completed World='%s' PC='%s' Pawn='%s' PlayerInput='%s' Action='%s' SessionSerial=%llu EvaluationSerial=%llu EntryFrame=%llu CompletedFrame=%llu ObservationRevision=%llu ValueState=%s ActionValue='%s' ValueDiagnostic='%s' PhysicalRequest=%llu"),
			*WorldPath, *ControllerPath, *PawnPath, *ProducerPath, *ActionPath,
			static_cast<unsigned long long>(OriginalSession.SessionSerial), static_cast<unsigned long long>(EvaluationSerial),
			static_cast<unsigned long long>(EvaluationFrame), static_cast<unsigned long long>(CompletedFrame),
			static_cast<unsigned long long>(EvaluationObservationRevision), bValueReadable ? TEXT("Readable") : TEXT("Unavailable"),
			*ActionValue, *ValueDiagnostic, static_cast<unsigned long long>(PhysicalRequest));
	}
	Observers.Broadcast(EGGYGOMovementInputEvaluationState::Completed, FString());
}

void UGGYGOPlayerInput::EvaluateBlockedInputComponent(UInputComponent* Component)
{
	if (Component == SessionComponent.Get())
	{
		EndMovementInputSession(CurrentSession, TEXT("InputStackBlocked"));
	}
	Super::EvaluateBlockedInputComponent(Component);
}

void UGGYGOPlayerInput::BeginDestroy()
{
	bEndingInput = true;
	if (KeyBindingMenuObservation)
	{
		KeyBindingMenuObservation->Finish();
		KeyBindingMenuObservation.Reset();
	}
	if (CurrentSession.SessionSerial == 0)
	{
		RetireOriginalQualification(TEXT("ProducerDestroyed"));
	}
	EndMovementInputSession(CurrentSession, TEXT("ProducerDestroyed"));
	ProducerOriginResource.Reset();
	MovementSourceObligations.Reset();
	PhysicalSources.Reset();
	Super::BeginDestroy();
}
