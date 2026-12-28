#include "NPCChatWidget.h"
#include "NPCDialogComponent.h"
#include "Components/ScrollBox.h"
#include "Components/VerticalBox.h"
#include "Components/EditableTextBox.h"
#include "Components/Button.h"
#include "Components/TextBlock.h"
#include "GameFramework/PlayerController.h"
#include "GameFramework/Pawn.h"
#include "GameFramework/PawnMovementComponent.h"
#include "NPCDialogSubsystem.h"

void UNPCChatWidget::NativeConstruct()
{
	Super::NativeConstruct();

	if (SendButton)
	{
		SendButton->OnClicked.AddDynamic(this, &UNPCChatWidget::HandleSendClicked);
	}

	if (CloseButton) 
	{
		CloseButton->OnClicked.AddDynamic(this, &UNPCChatWidget::CloseChatWindow);
	}

	if (PlayerInputBox)
	{
		PlayerInputBox->OnTextCommitted.AddDynamic(this, &UNPCChatWidget::HandlePlayerInputCommitted);
	}

	if (UGameInstance* GI = GetGameInstance())
	{
		if (UNPCDialogSubsystem* Subsystem = GI->GetSubsystem<UNPCDialogSubsystem>())
		{
			Subsystem->OnNPCTokenStreamed.AddDynamic(this, &UNPCChatWidget::HandleTokenStreamed);
		}
	}

	LockPlayerMovement();
}

void UNPCChatWidget::NativeDestruct()
{
	// Here rather than in CloseChatWindow, so the player is never left stuck
	// when the window disappears some other way.
	UnlockPlayerMovement();

	if (UGameInstance* GI = GetGameInstance())
	{
		if (UNPCDialogSubsystem* Subsystem = GI->GetSubsystem<UNPCDialogSubsystem>())
		{
			Subsystem->OnNPCTokenStreamed.RemoveDynamic(this, &UNPCChatWidget::HandleTokenStreamed);
		}
	}

	Super::NativeDestruct();
}

void UNPCChatWidget::LockPlayerMovement()
{
	APlayerController* PC = GetOwningPlayer();
	if (!PC || bMovementLocked)
	{
		return;
	}
	bMovementLocked = true;

	// The window takes over the keyboard, so the game never hears that a held
	// key was released and would keep walking. Forget held keys and ignore movement.
	PC->FlushPressedKeys();
	PC->SetIgnoreMoveInput(true);

	// Also drop the speed the player already had, instead of sliding to a stop.
	if (APawn* Pawn = PC->GetPawn())
	{
		Pawn->ConsumeMovementInputVector();
		if (UPawnMovementComponent* Movement = Pawn->GetMovementComponent())
		{
			Movement->StopMovementImmediately();
		}
	}
}

void UNPCChatWidget::UnlockPlayerMovement()
{
	if (!bMovementLocked)
	{
		return;
	}
	bMovementLocked = false;

	if (APlayerController* PC = GetOwningPlayer())
	{
		PC->SetIgnoreMoveInput(false);
	}
}

void UNPCChatWidget::HandleTokenStreamed(FName StreamedNPCId, const FString& Token)
{
	//UE_LOG(LogTemp, Log, TEXT("Widget received token for '%s' (target is '%s')"), *StreamedNPCId.ToString(), TargetDialogueComponent ? *TargetDialogueComponent->NPCId.ToString() : TEXT("NULL"));

	if (!TargetDialogComponent || StreamedNPCId != TargetDialogComponent->NPCId || !HistoryContainer)
	{
		return;
	}

	if (!CurrentStreamingLine)
	{
		CurrentStreamingLine = NewObject<UTextBlock>(this);
		CurrentStreamingLine->SetAutoWrapText(true);
		HistoryContainer->AddChildToVerticalBox(CurrentStreamingLine);
		CurrentStreamingText.Empty();
	}

	CurrentStreamingText += Token;

	CurrentStreamingLine->SetText(FText::Format(
		NSLOCTEXT("NPCChat", "ChatLineFormat", "{0}: {1}"),
		NPCDisplayName,
		FText::FromString(CurrentStreamingText)
	));

	if (HistoryScrollBox)
	{
		HistoryScrollBox->ScrollToEnd();
	}
}

void UNPCChatWidget::SetTargetNPC(UNPCDialogComponent* InDialogueComponent, const FText& InNPCDisplayName)
{
	TargetDialogComponent = InDialogueComponent;
	NPCDisplayName = InNPCDisplayName;

	if (HistoryContainer)
	{
		HistoryContainer->ClearChildren();
	}

	// Replay any history loaded from disk so re-opening the window shows
	// past conversation instead of starting blank, even though the
	// subsystem already had this context loaded for prompting purposes.
	if (TargetDialogComponent)
	{
		for (const FNPCConversationEntry& Entry : TargetDialogComponent->GetConversationHistory())
		{
			const FText Speaker = (Entry.Speaker == ENPCDialogSpeaker::Player)
				? FText::FromString(TEXT("You"))
				: NPCDisplayName;
			AppendMessageToHistory(Speaker, Entry.Text);
		}
	}

	bWaitingForResponse = false;
	if (PlayerInputBox)
	{
		PlayerInputBox->SetIsEnabled(true);
		PlayerInputBox->SetKeyboardFocus();
	}
}

void UNPCChatWidget::HandleSendClicked()
{
	if (PlayerInputBox)
	{
		SubmitPlayerLine(PlayerInputBox->GetText().ToString());
	}
}

void UNPCChatWidget::HandlePlayerInputCommitted(const FText& Text, ETextCommit::Type CommitMethod)
{
	// Only submit on Enter - ignore focus-lost commits so clicking elsewhere
	// in the window doesn't accidentally send a half-typed message.
	if (CommitMethod == ETextCommit::OnEnter)
	{
		SubmitPlayerLine(Text.ToString());
	}
}

void UNPCChatWidget::SubmitPlayerLine(const FString& PlayerLine)
{
	if (PlayerLine.IsEmpty() || !TargetDialogComponent || bWaitingForResponse)
	{
		return;
	}

	AppendMessageToHistory(FText::FromString(TEXT("You")), PlayerLine);

	if (PlayerInputBox)
	{
		PlayerInputBox->SetText(FText::GetEmpty());
		PlayerInputBox->SetIsEnabled(false); // Disabled until the response comes back.
	}
	bWaitingForResponse = true;

	FOnDialogResponse Callback;
	Callback.BindDynamic(this, &UNPCChatWidget::HandleNPCResponse);
	TargetDialogComponent->SendPlayerInput(PlayerLine, Callback);
}

void UNPCChatWidget::HandleNPCResponse(const FString& Response)
{
	if (!CurrentStreamingLine)
	{
		// Streaming never produced a visible line for this response - either
		// the token delegate didn't fire or didn't reach this widget. Fall
		// back to the old behavior so the player still sees the reply
		// instead of a blank gap, while we track down why streaming failed.
		AppendMessageToHistory(NPCDisplayName, Response);
	}

	CurrentStreamingLine = nullptr;
	CurrentStreamingText.Empty();

	bWaitingForResponse = false;
	if (PlayerInputBox)
	{
		PlayerInputBox->SetIsEnabled(true);
		PlayerInputBox->SetKeyboardFocus();
	}
}

void UNPCChatWidget::AppendMessageToHistory(const FText& Speaker, const FString& MessageText)
{
	if (!HistoryContainer)
	{
		return;
	}

	UTextBlock* Line = NewObject<UTextBlock>(this);
	Line->SetText(FText::Format(
		NSLOCTEXT("NPCChat", "ChatLineFormat", "{0}: {1}"),
		Speaker,
		FText::FromString(MessageText)
	));
	Line->SetAutoWrapText(true);

	HistoryContainer->AddChildToVerticalBox(Line);

	if (HistoryScrollBox)
	{
		HistoryScrollBox->ScrollToEnd();
	}
}

void UNPCChatWidget::CloseChatWindow()
{
	if (TargetDialogComponent)
	{
		TargetDialogComponent->SaveConversation();
	}

	if (APlayerController* PC = GetOwningPlayer())
	{
		FInputModeGameOnly InputMode;
		PC->SetInputMode(InputMode);
		PC->bShowMouseCursor = false;
	}

	RemoveFromParent();
}