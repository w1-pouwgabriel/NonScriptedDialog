#include "NPCActor.h"
#include "Kismet/GameplayStatics.h"
#include "GameFramework/PlayerController.h"
#include "Blueprint/WidgetBlueprintLibrary.h"
#include "Animation/AnimationAsset.h"
#include "Components/SkeletalMeshComponent.h"
#include "Components/StaticMeshComponent.h"
#include "Components/TextRenderComponent.h"

ANPCActor::ANPCActor()
{
	PrimaryActorTick.bCanEverTick = false;

	DialogComponent = CreateDefaultSubobject<UNPCDialogComponent>(TEXT("DialogComponent"));
}

void ANPCActor::OnConstruction(const FTransform& Transform)
{
	Super::OnConstruction(Transform);
	BuildAppearance();
}

void ANPCActor::BeginPlay()
{
	Super::BeginPlay();

	// Actors loaded with a level do not run OnConstruction again in game.
	if (!NameTag)
	{
		BuildAppearance();
	}
}

void ANPCActor::BuildAppearance()
{
	if (IsValid(BodyComponent))
	{
		BodyComponent->DestroyComponent();
	}
	BodyComponent = nullptr;
	if (IsValid(NameTag))
	{
		NameTag->DestroyComponent();
	}
	NameTag = nullptr;

	if (CharacterMesh)
	{
		// Hidden, not removed: they still block the player.
		TInlineComponentArray<UStaticMeshComponent*> Placeholders(this);
		for (UStaticMeshComponent* Placeholder : Placeholders)
		{
			Placeholder->SetVisibility(false);
		}

		BodyComponent = NewObject<USkeletalMeshComponent>(this, NAME_None, RF_Transient);
		// Lets the editor clean this up when it rebuilds the actor. Otherwise it
		// survives the rebuild, becomes the root, and the NPC jumps to the origin.
		BodyComponent->CreationMethod = EComponentCreationMethod::UserConstructionScript;
		BodyComponent->SetupAttachment(GetRootComponent());
		BodyComponent->SetRelativeRotation(FRotator(0.0f, -90.0f, 0.0f)); // Mannequins face +Y, actors face +X.
		BodyComponent->SetCollisionEnabled(ECollisionEnabled::NoCollision);
		BodyComponent->SetSkeletalMeshAsset(CharacterMesh);
		BodyComponent->RegisterComponent();
		if (IdleAnimation)
		{
			BodyComponent->PlayAnimation(IdleAnimation, true);
		}
	}

	if (const UNPCCharacterSheetAsset* Sheet = DialogComponent ? DialogComponent->CharacterSheetAsset : nullptr)
	{
		NameTag = NewObject<UTextRenderComponent>(this, NAME_None, RF_Transient);
		NameTag->CreationMethod = EComponentCreationMethod::UserConstructionScript; // Same reason as BodyComponent.
		NameTag->SetupAttachment(GetRootComponent());
		NameTag->SetRelativeLocation(FVector(0.0f, 0.0f, CharacterMesh ? 210.0f : 270.0f));
		NameTag->SetHorizontalAlignment(EHTA_Center);
		NameTag->SetWorldSize(28.0f);
		NameTag->SetText(FText::FromString(FString::Printf(TEXT("%s - %s"), *Sheet->CharacterSheet.CharacterName, *Sheet->CharacterSheet.Role)));
		NameTag->RegisterComponent();
	}
}

void ANPCActor::TalkTo(const FString& PlayerLine)
{
	if (!DialogComponent)
	{
		return;
	}

	// FOnDialogResponse is a dynamic delegate, so it must bind to a
	// UFUNCTION() on a UObject, a raw lambda or std::function won't work here.
	FOnDialogResponse Callback;
	Callback.BindDynamic(this, &ANPCActor::OnDialogueResponseReceived);

	DialogComponent->SendPlayerInput(PlayerLine, Callback);
}

void ANPCActor::OpenDialogueUI()
{
	APlayerController* PC = UGameplayStatics::GetPlayerController(this, 0);
	if (!PC || !ChatWidgetClass || !DialogComponent)
	{
		return;
	}

	UNPCChatWidget* ChatWidget = CreateWidget<UNPCChatWidget>(PC, ChatWidgetClass);
	if (!ChatWidget)
	{
		return;
	}

	FText DisplayName = FText::FromString(GetName());
	if (DialogComponent->CharacterSheetAsset)
	{
		DisplayName = FText::FromString(DialogComponent->CharacterSheetAsset->CharacterSheet.CharacterName);
	}

	ChatWidget->SetTargetNPC(DialogComponent, DisplayName);
	ChatWidget->AddToViewport();

	FInputModeUIOnly InputMode;
	InputMode.SetWidgetToFocus(ChatWidget->TakeWidget());
	InputMode.SetLockMouseToViewportBehavior(EMouseLockMode::DoNotLock);
	PC->SetInputMode(InputMode);
	PC->bShowMouseCursor = true;
}

void ANPCActor::OnDialogueResponseReceived(const FString& Response)
{
	// This fires once the shared model actually produces text for THIS NPC's
	// request - could be delayed if other NPCs' requests were ahead in queue.
	UE_LOG(LogTemp, Log, TEXT("%s says: %s"), *GetName(), *Response);

	// TODO: replace with your actual presentation - feed this into a dialogue
	// UI widget, subtitle text, or a text-to-speech call.
}